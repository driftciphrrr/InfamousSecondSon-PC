// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// DLAA through NVIDIA Streamline with DLLs loaded at run time (vk_dlss.h). Adapted from axylpup's
// inFAMOUS Second Son build (GPL-2.0-or-later). Only the
// MIT-licensed Streamline headers are compiled in; the interposer is loaded after its NVIDIA
// signature is checked, and everything else goes through it.

// sl_security.h includes windows.h and defines non-inline functions: first, and in this file only.
#include <sl_security.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <type_traits>
#include <vector>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "render/game_menu.h"
#include "render/vulkan/vk_dlss.h"
#include "render/vulkan/vk_fsr3.h"

#include <sl.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_helpers_vk.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

namespace Render::Vk::Dlss {

void ToggleByUser() {
    if (!g_ready.load(std::memory_order_relaxed)) {
        LOG_INFO(Render_Vulkan, "DLSS: not running (see the DLSS lines at start-up)");
        return;
    }
    const bool on = !g_user_on.load(std::memory_order_relaxed);
    // Off at start on a PC without DLSS: FSR 3 is the upscaler there.
    if (on && !Fsr3::Active() && !StreamlineReady()) {
        Fsr3::SetActive(true);
    }
    g_user_on.store(on, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "DLSS: {}", on ? "on" : "off (the game's own anti-aliasing)");
}


namespace {

struct Api {
    HMODULE module{};
    PFun_slInit* init{};
    PFun_slShutdown* shutdown{};
    PFun_slIsFeatureSupported* is_feature_supported{};
    PFun_slGetFeatureRequirements* get_feature_requirements{};
    PFun_slSetVulkanInfo* set_vulkan_info{};
    PFun_slGetFeatureFunction* get_feature_function{};
    PFun_slGetNewFrameToken* get_new_frame_token{};
    PFun_slSetConstants* set_constants{};
    PFun_slEvaluateFeature* evaluate_feature{};
    PFun_slFreeResources* free_resources{};
    PFN_vkGetDeviceProcAddr get_device_proc_addr{};
    PFun_slDLSSSetOptions* dlss_set_options{};
    PFun_slDLSSGetOptimalSettings* dlss_get_optimal{};
    PFN_vkQueuePresentKHR present{};
    PFun_slSetTagForFrame* set_tag_for_frame{};
    PFun_slDLSSGSetOptions* dlssg_set_options{};
    PFun_slDLSSGGetState* dlssg_get_state{};
    PFun_slReflexSetOptions* reflex_set_options{};
    PFun_slReflexSleep* reflex_sleep{};
    PFun_slPCLSetMarker* pcl_set_marker{};
};

Api g_api;
bool g_initialized = false; ///< slInit succeeded
bool g_device_ok = false;   ///< slSetVulkanInfo succeeded and the DLSS functions exist
bool g_sl_device = false;   ///< DLSS runs on the device being made (DeviceSupported)
std::vector<const char*> g_device_extensions;
/// Features loaded besides DLSS, while still wanted (dropped when unsupported).
bool g_load_fg = false;
bool g_load_reflex = false;
/// Their functions were found once the device existed.
bool g_fg_ok = false;
bool g_reflex_ok = false;
u32 g_fg_max = 1;
ExtraQueues g_extra_queues{};
SwapchainFunctions g_swapchain{};
std::atomic<u64> g_frame{1};
std::atomic<u64> g_tagged_frame{0};
/// What frame generation and Reflex were last set to (presenter thread).
u32 g_fg_applied = ~0u;
u32 g_reflex_applied = ~0u;
u64 g_fg_frames_on = 0;
u32 g_options_preset = ~0u; ///< The preset the options were last set with...
u32 g_options_width = 0;    ///< ...and the output size.
u32 g_options_height = 0;
Mode g_options_mode = Mode::Off; ///< ...the mode, and the game's render size.
u32 g_options_in_width = 0;
u32 g_options_in_height = 0;
bool g_options_nofit = false; ///< No DLSS mode takes the input into the output.
std::chrono::steady_clock::time_point g_last_eval{};
u64 g_evaluated = 0;
u64 g_failed = 0;

/// A fixed id for this project, which Streamline takes with the engine version instead of an
/// NVIDIA application id.
constexpr const char* ProjectId = "3f8b2c71-9d4e-4a06-b5e2-6c1d7a9e0f43";
constexpr const char* EngineVersion = "infamous-second-son-pc-1";

std::filesystem::path ExeDir() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) {
            return {};
        }
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    return std::filesystem::path{buf}.parent_path();
}

void LogMessage(sl::LogType type, const char* msg) {
    std::string text{msg ? msg : ""};
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    if (type == sl::LogType::eError) {
        LOG_ERROR(Render_Vulkan, "Streamline: {}", text);
    } else if (type == sl::LogType::eWarn) {
        LOG_WARNING(Render_Vulkan, "Streamline: {}", text);
    } else {
        // NGX's info lines are most of a log; kept at debug level (log_filter to see them).
        LOG_DEBUG(Render_Vulkan, "Streamline: {}", text);
    }
}

template <typename T>
bool Resolve(T*& out, const char* name) {
    out = reinterpret_cast<T*>(GetProcAddress(g_api.module, name));
    if (!out) {
        LOG_WARNING(Render_Vulkan, "DLSS: sl.interposer.dll has no {}", name);
    }
    return out != nullptr;
}

bool Startup() {
    static bool tried = false;
    if (tried) {
        return g_initialized;
    }
    tried = true;
    if (!Enabled()) {
        LOG_INFO(Render_Vulkan, "DLSS: off in settings.ini");
        return false;
    }
    if (const char* v = std::getenv("INFAMOUS_DLSS_UNSUPPORTED"); v && v[0] == '1') {
        LOG_INFO(Render_Vulkan, "DLSS: no RTX card, Streamline left out");
        return false;
    }
    const auto dir = ExeDir() / "dlss";
    const auto interposer = dir / "sl.interposer.dll";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(interposer, ec)) {
        LOG_INFO(Render_Vulkan,
                 "DLSS: {} not found, the game's own anti-aliasing stays (NVIDIA's "
                 "sl.interposer.dll, sl.common.dll, sl.dlss.dll and nvngx_dlss.dll go there)",
                 interposer.string());
        return false;
    }
    if (!sl::security::verifyEmbeddedSignature(interposer.wstring().c_str())) {
        LOG_ERROR(Render_Vulkan, "DLSS: {} has no valid NVIDIA signature, not loaded",
                  interposer.string());
        return false;
    }
    g_api.module = LoadLibraryW(interposer.wstring().c_str());
    if (!g_api.module) {
        LOG_ERROR(Render_Vulkan, "DLSS: loading {} failed ({})", interposer.string(),
                  GetLastError());
        return false;
    }
    bool ok = Resolve(g_api.init, "slInit") && Resolve(g_api.shutdown, "slShutdown") &&
              Resolve(g_api.is_feature_supported, "slIsFeatureSupported") &&
              Resolve(g_api.get_feature_requirements, "slGetFeatureRequirements") &&
              Resolve(g_api.set_vulkan_info, "slSetVulkanInfo") &&
              Resolve(g_api.get_feature_function, "slGetFeatureFunction") &&
              Resolve(g_api.get_new_frame_token, "slGetNewFrameToken") &&
              Resolve(g_api.set_constants, "slSetConstants") &&
              Resolve(g_api.evaluate_feature, "slEvaluateFeature") &&
              Resolve(g_api.free_resources, "slFreeResources") &&
              Resolve(g_api.set_tag_for_frame, "slSetTagForFrame");
    g_api.get_device_proc_addr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        GetProcAddress(g_api.module, "vkGetDeviceProcAddr"));
    if (!ok || !g_api.get_device_proc_addr) {
        return false;
    }

    static const std::wstring plugin_dir = dir.wstring();
    static const wchar_t* plugin_paths[] = {plugin_dir.c_str()};
    // Reflex (with its latency markers) when its DLLs are there; frame generation also when the
    // player has it on at start, as it makes the swapchain and asks for queues of its own.
    const auto have = [&dir](const char* name) {
        std::error_code e;
        return std::filesystem::is_regular_file(dir / name, e);
    };
    const char* fg_env = std::getenv("INFAMOUS_DLSS_FG");
    const std::string fg{fg_env ? fg_env : ""};
    g_load_reflex = have("sl.reflex.dll") && have("sl.pcl.dll");
    // Frame generation loads whenever its DLLs are there, off until picked, so PC settings can
    // switch it on while playing (DeviceSupported drops it on cards without it). dlss_fg = never
    // keeps it out (Streamline's swapchain then isn't used).
    g_load_fg = g_load_reflex && fg != "never" && have("sl.dlss_g.dll") &&
                have("nvngx_dlssg.dll");
    if (g_fg_frames.load() != 0 && !g_load_fg) {
        LOG_WARNING(Render_Vulkan, "DLSS: frame generation asked for, but sl.dlss_g.dll, "
                                   "nvngx_dlssg.dll, sl.reflex.dll and sl.pcl.dll aren't all in {}",
                    dir.string());
    }
    static std::vector<sl::Feature> features;
    features = {sl::kFeatureDLSS};
    if (g_load_reflex) {
        features.push_back(sl::kFeatureReflex);
        features.push_back(sl::kFeaturePCL);
    }
    if (g_load_fg) {
        features.push_back(sl::kFeatureDLSS_G);
    }
    sl::Preferences prefs{};
    prefs.showConsole = false;
    // INFAMOUS_DLSS_VERBOSE=1: Streamline's verbose log, for when it doesn't start.
    const char* verbose = std::getenv("INFAMOUS_DLSS_VERBOSE");
    prefs.logLevel =
        verbose && verbose[0] == '1' ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
    prefs.pathsToPlugins = plugin_paths;
    prefs.numPathsToPlugins = 1;
    prefs.pathToLogsAndData = nullptr; // Messages come to our log through the callback.
    prefs.logMessageCallback = &LogMessage;
    // Manual hooking: the device is ours, and only the present goes through Streamline. No
    // downloads: exactly the files in dlss\ are used.
    prefs.flags = sl::PreferenceFlags::eUseManualHooking |
                  sl::PreferenceFlags::eUseFrameBasedResourceTagging |
                  sl::PreferenceFlags::eDisableCLStateTracking;
    prefs.featuresToLoad = features.data();
    prefs.numFeaturesToLoad = static_cast<u32>(features.size());
    prefs.applicationId = 0;
    prefs.engine = sl::EngineType::eCustom;
    prefs.engineVersion = EngineVersion;
    prefs.projectId = ProjectId;
    prefs.renderAPI = sl::RenderAPI::eVulkan;
    const sl::Result init = g_api.init(prefs, sl::kSDKVersion);
    if (init != sl::Result::eOk) {
        LOG_ERROR(Render_Vulkan, "DLSS: slInit failed ({})", static_cast<int>(init));
        return false;
    }
    g_initialized = true;
    LOG_INFO(Render_Vulkan, "DLSS: Streamline loaded from {} (Reflex {}, frame generation {})",
             dir.string(), g_load_reflex ? "loaded" : "not there",
             g_load_fg ? "loaded" : "off");
    return true;
}

/// The player's choices at start, whichever upscaler runs (sharpness applies to FSR 3 too).
void ReadOptions() {
    const auto setting = [](const char* name) {
        const char* v = std::getenv(name);
        return std::string{v ? v : ""};
    };
    const std::string fg = setting("INFAMOUS_DLSS_FG");
    g_fg_frames.store(fg == "2x" ? 1 : fg == "3x" ? 2 : fg == "4x" ? 3 : 0);
    const std::string jitter = setting("INFAMOUS_DLSS_JITTER");
    g_jitter_mode.store(jitter == "game"      ? 0
                        : jitter == "flipped" ? 2
                        : jitter == "flip_x"  ? 3
                        : jitter == "flip_y"  ? 4
                                              : 1);
    g_pre_aa.store(setting("INFAMOUS_DLSS_PRE_AA") != "0");
    const std::string reflex = setting("INFAMOUS_REFLEX");
    g_reflex_mode.store(reflex == "off" ? 0 : reflex == "boost" ? 2 : 1);
    g_preset.store(PresetFromName(setting("INFAMOUS_DLSS_PRESET")));
    if (const std::string sharpness = setting("INFAMOUS_DLSS_SHARPNESS"); !sharpness.empty()) {
        g_sharpness.store(SharpnessFromName(sharpness));
    }
    // dlss = false and fsr3 = off start with neither; PC settings or Page Up turn one on.
    g_user_on.store(GetMode() != Mode::Off);
}

/// Adds one feature's Vulkan needs to what the instance and device get; false when it can't run.
bool AddRequirements(sl::Feature feature, const char* name, std::vector<const char*>& extensions) {
    sl::FeatureRequirements req{};
    if (const sl::Result r = g_api.get_feature_requirements(feature, req); r != sl::Result::eOk) {
        LOG_WARNING(Render_Vulkan, "DLSS: {} not available on this system ({})", name,
                    static_cast<int>(r));
        return false;
    }
    const auto add = [](std::vector<const char*>& list, const char* ext) {
        if (std::ranges::none_of(list, [ext](const char* e) { return std::strcmp(e, ext) == 0; })) {
            list.push_back(ext);
        }
    };
    for (u32 i = 0; i < req.vkNumInstanceExtensions; ++i) {
        add(extensions, req.vkInstanceExtensions[i]);
    }
    for (u32 i = 0; i < req.vkNumDeviceExtensions; ++i) {
        add(g_device_extensions, req.vkDeviceExtensions[i]);
    }
    g_extra_queues.graphics += req.vkNumGraphicsQueuesRequired;
    g_extra_queues.compute += req.vkNumComputeQueuesRequired;
    g_extra_queues.optical_flow += req.vkNumOpticalFlowQueuesRequired;
    LOG_INFO(Render_Vulkan,
             "DLSS: {} asks for {} instance and {} device extensions, {} graphics, {} compute and "
             "{} optical flow queues",
             name, req.vkNumInstanceExtensions, req.vkNumDeviceExtensions,
             req.vkNumGraphicsQueuesRequired, req.vkNumComputeQueuesRequired,
             req.vkNumOpticalFlowQueuesRequired);
    return true;
}

sl::Resource MakeResource(const EvalImage& img) {
    sl::Resource res{sl::ResourceType::eTex2d, static_cast<void*>(static_cast<VkImage>(img.image)),
                     nullptr, static_cast<void*>(static_cast<VkImageView>(img.view)),
                     static_cast<u32>(static_cast<VkImageLayout>(img.layout))};
    res.width = img.width;
    res.height = img.height;
    res.nativeFormat = static_cast<u32>(static_cast<VkFormat>(img.format));
    res.mipLevels = 1;
    res.arrayLayers = 1;
    res.flags = 0;
    res.usage = static_cast<u32>(static_cast<VkImageUsageFlags>(img.usage));
    return res;
}

sl::FrameToken* Token(u64 frame) {
    sl::FrameToken* token = nullptr;
    const u32 index = static_cast<u32>(frame);
    if (g_api.get_new_frame_token(token, &index) != sl::Result::eOk) {
        return nullptr;
    }
    return token;
}

void Marker(sl::PCLMarker marker, u64 frame) {
    if (!g_reflex_ok || Fsr3::Active()) {
        return;
    }
    if (sl::FrameToken* token = Token(frame)) {
        g_api.pcl_set_marker(marker, *token);
    }
}

/// Puts the player's frame generation and Reflex choices into effect when they changed (the
/// presenter thread, the only one setting them). Frame generation runs only for frames DLSS made,
/// so menus and loading screens without it (or Page Up's own anti-aliasing) show as rendered.
void ApplyOptions(bool frame_has_inputs) {
    // Off in the game's pause menu too (Escape): NVIDIA wants it off in menus, and left on there
    // its presents waited 500 ms each on fences that never came, freezing the game.
    const bool paused = Render::GameMenu::pause_mode.load(std::memory_order_relaxed);
    const u32 fg = g_fg_ok && frame_has_inputs && !paused &&
                           g_user_on.load(std::memory_order_relaxed)
                       ? std::min(g_fg_frames.load(std::memory_order_relaxed), g_fg_max)
                       : 0;
    // Frame generation needs Reflex on.
    // Off with FSR 3: its presents don't go through Streamline, whose markers Reflex paces by.
    const u32 reflex = Fsr3::Active()
                           ? 0u
                           : std::max(g_reflex_mode.load(std::memory_order_relaxed),
                                      fg != 0 ? 1u : 0u);
    if (g_reflex_ok && reflex != g_reflex_applied) {
        sl::ReflexOptions options{};
        options.mode = reflex == 2   ? sl::ReflexMode::eLowLatencyWithBoost
                       : reflex == 1 ? sl::ReflexMode::eLowLatency
                                     : sl::ReflexMode::eOff;
        if (const sl::Result r = g_api.reflex_set_options(options); r == sl::Result::eOk) {
            g_reflex_applied = reflex;
            LOG_INFO(Render_Vulkan, "Reflex: {}",
                     reflex == 2 ? "on + boost" : reflex == 1 ? "on" : "off");
        } else {
            LOG_ERROR(Render_Vulkan, "Reflex: slReflexSetOptions failed ({})", static_cast<int>(r));
            g_reflex_applied = reflex;
        }
    }
    if (g_fg_ok && fg != g_fg_applied) {
        sl::DLSSGOptions options{};
        options.mode = fg != 0 ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        options.numFramesToGenerate = std::max(fg, 1u);
        options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        if (const sl::Result r = g_api.dlssg_set_options(sl::ViewportHandle{0u}, options);
            r != sl::Result::eOk) {
            LOG_ERROR(Render_Vulkan, "DLSS frame generation: slDLSSGSetOptions failed ({})",
                      static_cast<int>(r));
        } else if (fg == 0 || g_fg_applied == 0 || g_fg_applied == ~0u ||
                   (g_fg_frames_on & 255) == 0) {
            LOG_INFO(Render_Vulkan, "DLSS frame generation: {}",
                     fg != 0 ? fmt::format("{}x", fg + 1) : std::string{"off for now"});
        }
        g_fg_applied = fg;
        g_frames_shown_per_frame.store(fg + 1, std::memory_order_relaxed);
    }
}

void LogFrameGenState() {
    if (!g_fg_ok) {
        return;
    }
    sl::DLSSGState state{};
    if (g_api.dlssg_get_state(sl::ViewportHandle{0u}, state, nullptr) != sl::Result::eOk) {
        return;
    }
    LOG_INFO(Render_Vulkan,
             "DLSS frame generation: status {:#x}, {} frames presented since last report, up to "
             "{} generated a frame, {} MB",
             static_cast<u32>(state.status), state.numFramesActuallyPresented,
             state.numFramesToGenerateMax, state.estimatedVRAMUsageInBytes >> 20);
}

} // Anonymous namespace

bool StreamlineReady() {
    return g_device_ok;
}

void AddInstanceExtensions(std::vector<const char*>& extensions) {
    ReadOptions();
    Fsr3::Startup();
    if (!Startup()) {
        return;
    }
    if (!AddRequirements(sl::kFeatureDLSS, "DLSS", extensions) || g_device_extensions.empty()) {
        LOG_WARNING(Render_Vulkan, "DLSS: not available, the game's own anti-aliasing stays");
        g_device_extensions.clear();
        return;
    }
    if (g_load_reflex) {
        g_load_reflex = AddRequirements(sl::kFeatureReflex, "Reflex", extensions) &&
                        AddRequirements(sl::kFeaturePCL, "PC latency markers", extensions);
    }
    if (g_load_fg) {
        g_load_fg =
            g_load_reflex && AddRequirements(sl::kFeatureDLSS_G, "frame generation", extensions);
    }
}

ExtraQueues RequiredQueues() {
    return g_sl_device ? g_extra_queues : ExtraQueues{};
}

bool DeviceSupported(vk::PhysicalDevice physical_device) {
    // FSR 3 runs on any GPU, with no device extensions of its own.
    const bool fsr3 = Fsr3::Startup();
    if (!g_initialized || g_device_extensions.empty()) {
        return fsr3;
    }
    const auto chain = physical_device
                           .getProperties2<vk::PhysicalDeviceProperties2,
                                           vk::PhysicalDeviceIDProperties>();
    const auto& id = chain.get<vk::PhysicalDeviceIDProperties>();
    sl::AdapterInfo adapter{};
    adapter.vkPhysicalDevice = static_cast<VkPhysicalDevice>(physical_device);
    if (id.deviceLUIDValid) {
        adapter.deviceLUID = const_cast<u8*>(id.deviceLUID.data());
        adapter.deviceLUIDSizeInBytes = VK_LUID_SIZE;
    }
    const sl::Result r = g_api.is_feature_supported(sl::kFeatureDLSS, adapter);
    if (r != sl::Result::eOk) {
        LOG_WARNING(Render_Vulkan,
                    "DLSS: not supported on this GPU or driver ({}), the game's own "
                    "anti-aliasing stays",
                    static_cast<int>(r));
        g_device_extensions.clear();
        return fsr3;
    }
    g_sl_device = true;
    // The others only lose themselves; their extensions and queues stay asked for (harmless).
    if (g_load_reflex) {
        if (const sl::Result rr = g_api.is_feature_supported(sl::kFeatureReflex, adapter);
            rr != sl::Result::eOk) {
            LOG_WARNING(Render_Vulkan, "Reflex: not supported on this GPU or driver ({})",
                        static_cast<int>(rr));
            g_load_reflex = false;
            g_load_fg = false;
        }
    }
    if (g_load_fg) {
        if (const sl::Result fr = g_api.is_feature_supported(sl::kFeatureDLSS_G, adapter);
            fr != sl::Result::eOk) {
            LOG_WARNING(Render_Vulkan,
                        "DLSS frame generation: not supported on this GPU or driver ({}; it needs "
                        "an RTX 40 or 50 series card)",
                        static_cast<int>(fr));
            g_load_fg = false;
        }
    }
    return true;
}

const std::vector<const char*>& DeviceExtensions() {
    return g_device_extensions;
}

namespace {
void StreamlineDeviceCreated(vk::Instance instance, vk::PhysicalDevice physical_device,
                             vk::Device device, const QueuePlacement& queues);
} // Anonymous namespace

void DeviceCreated(vk::Instance instance, vk::PhysicalDevice physical_device, vk::Device device,
                   const QueuePlacement& queues) {
    if (g_initialized && g_sl_device) {
        StreamlineDeviceCreated(instance, physical_device, device, queues);
    }
    // Our present queue: the second of ours when there are more (Instance::CreateDevice).
    const vk::Queue present =
        device.getQueue(queues.family, queues.extra_first > 1 ? 1 : queues.own_index);
    if (Fsr3::DeviceCreated(instance, physical_device, device, queues, present)) {
        g_ready.store(true, std::memory_order_relaxed);
    }
    // The upscaler picked in settings.ini, if it's here; else none until one is picked.
    const bool fsr3 = Fsr3::Wanted() && Fsr3::Ready();
    Fsr3::SetActive(fsr3);
    if (!fsr3 && !g_device_ok) {
        g_user_on.store(false, std::memory_order_relaxed);
    }
    LOG_INFO(Render_Vulkan, "Upscalers: DLSS {}, FSR 3 {}; at start {}",
             g_device_ok ? "ready" : "not here", Fsr3::Ready() ? "ready" : "not here",
             !g_user_on.load(std::memory_order_relaxed) ? "none"
             : fsr3                                     ? "FSR 3"
                                                        : "DLSS");
    Common::Log::Flush();
}

namespace {
void StreamlineDeviceCreated(vk::Instance instance, vk::PhysicalDevice physical_device,
                             vk::Device device, const QueuePlacement& queues) {
    sl::VulkanInfo info{};
    info.device = static_cast<VkDevice>(device);
    info.instance = static_cast<VkInstance>(instance);
    info.physicalDevice = static_cast<VkPhysicalDevice>(physical_device);
    // Streamline's own queues: the extra graphics ones, then the compute ones, after ours.
    info.graphicsQueueFamily = queues.family;
    info.graphicsQueueIndex = g_extra_queues.graphics != 0 ? queues.extra_first : queues.own_index;
    info.computeQueueFamily = queues.family;
    info.computeQueueIndex = g_extra_queues.compute != 0
                                 ? queues.extra_first + g_extra_queues.graphics
                                 : queues.own_index;
    info.opticalFlowQueueFamily = queues.optical_flow_family;
    info.opticalFlowQueueIndex = queues.optical_flow_index;
    info.useNativeOpticalFlowMode = queues.optical_flow;
    LOG_INFO(Render_Vulkan, "DLSS: slSetVulkanInfo");
    Common::Log::Flush();
    if (const sl::Result r = g_api.set_vulkan_info(info); r != sl::Result::eOk) {
        LOG_ERROR(Render_Vulkan, "DLSS: slSetVulkanInfo failed ({})", static_cast<int>(r));
        return;
    }
    void* fn = nullptr;
    if (g_api.get_feature_function(sl::kFeatureDLSS, "slDLSSSetOptions", fn) != sl::Result::eOk ||
        !fn) {
        LOG_ERROR(Render_Vulkan, "DLSS: the DLSS plugin did not start (nvngx_dlss.dll "
                                 "missing?), the game's own anti-aliasing stays");
        return;
    }
    g_api.dlss_set_options = reinterpret_cast<PFun_slDLSSSetOptions*>(fn);
    if (g_api.get_feature_function(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", fn) ==
            sl::Result::eOk &&
        fn) {
        g_api.dlss_get_optimal = reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(fn);
    }
    g_api.present = reinterpret_cast<PFN_vkQueuePresentKHR>(
        g_api.get_device_proc_addr(static_cast<VkDevice>(device), "vkQueuePresentKHR"));
    if (!g_api.present) {
        LOG_ERROR(Render_Vulkan, "DLSS: Streamline has no present, DLSS stays off");
        return;
    }
    g_device_ok = true;
    g_ready.store(true, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "DLSS: ready (DLAA at the game's 1920x1080; Page Up switches it)");

    const auto feature_fn = [](sl::Feature feature, const char* name, auto*& out) {
        void* f = nullptr;
        if (g_api.get_feature_function(feature, name, f) != sl::Result::eOk || !f) {
            LOG_WARNING(Render_Vulkan, "DLSS: no {}", name);
            return false;
        }
        out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(f);
        return true;
    };
    if (g_load_reflex) {
        g_reflex_ok = feature_fn(sl::kFeatureReflex, "slReflexSetOptions",
                                 g_api.reflex_set_options) &&
                      feature_fn(sl::kFeatureReflex, "slReflexSleep", g_api.reflex_sleep) &&
                      feature_fn(sl::kFeaturePCL, "slPCLSetMarker", g_api.pcl_set_marker);
    }
    if (g_load_fg && g_reflex_ok) {
        g_fg_ok = feature_fn(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_api.dlssg_set_options) &&
                  feature_fn(sl::kFeatureDLSS_G, "slDLSSGGetState", g_api.dlssg_get_state);
        if (g_fg_ok) {
            // Streamline makes the swapchain and presents the generated frames from it.
            const auto vkdev = static_cast<VkDevice>(device);
            const auto fn = [vkdev](const char* name) {
                return g_api.get_device_proc_addr(vkdev, name);
            };
            g_swapchain.create = reinterpret_cast<PFN_vkCreateSwapchainKHR>(
                fn("vkCreateSwapchainKHR"));
            g_swapchain.destroy = reinterpret_cast<PFN_vkDestroySwapchainKHR>(
                fn("vkDestroySwapchainKHR"));
            g_swapchain.get_images = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(
                fn("vkGetSwapchainImagesKHR"));
            g_swapchain.acquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(
                fn("vkAcquireNextImageKHR"));
            g_swapchain.create_win32_surface = reinterpret_cast<PFN_vkVoidFunction>(
                GetProcAddress(g_api.module, "vkCreateWin32SurfaceKHR"));
            g_swapchain.destroy_surface = reinterpret_cast<PFN_vkDestroySurfaceKHR>(
                GetProcAddress(g_api.module, "vkDestroySurfaceKHR"));
            if (!g_swapchain.create || !g_swapchain.destroy || !g_swapchain.get_images ||
                !g_swapchain.acquire || !g_swapchain.create_win32_surface ||
                !g_swapchain.destroy_surface) {
                LOG_ERROR(Render_Vulkan, "DLSS frame generation: Streamline has no swapchain "
                                         "functions, frame generation off");
                g_swapchain = {};
                g_fg_ok = false;
            }
        }
        if (g_fg_ok) {
            sl::DLSSGState state{};
            if (g_api.dlssg_get_state(sl::ViewportHandle{0u}, state, nullptr) == sl::Result::eOk &&
                state.numFramesToGenerateMax != 0) {
                g_fg_max = state.numFramesToGenerateMax;
            }
            LOG_INFO(Render_Vulkan, "DLSS frame generation: ready, up to {}x on this GPU",
                     g_fg_max + 1);
        }
    }
    if (g_reflex_ok) {
        LOG_INFO(Render_Vulkan, "Reflex: ready");
    }
    Common::Log::Flush();
}
} // Anonymous namespace

bool FrameGenAvailable() {
    return g_fg_ok;
}

u32 FrameGenMaxFrames() {
    return g_fg_max;
}

bool ReflexAvailable() {
    return g_reflex_ok;
}

const SwapchainFunctions& Swapchain() {
    return g_swapchain;
}

SwapchainOwner WantedSwapchainOwner() {
    // Only with FSR frame generation on: FFX's presenter thread takes a good part of a core.
    if (Fsr3::FrameGenOn()) {
        return SwapchainOwner::Fsr3;
    }
    return g_fg_ok ? SwapchainOwner::Streamline : SwapchainOwner::Driver;
}

const SwapchainFunctions& SwapchainFor(SwapchainOwner owner) {
    static const SwapchainFunctions driver{};
    return owner == SwapchainOwner::Fsr3         ? Fsr3::Swapchain()
           : owner == SwapchainOwner::Streamline ? g_swapchain
                                                 : driver;
}

void FrameGenFailed(SwapchainOwner owner, const std::string& why) {
    if (owner == SwapchainOwner::Fsr3) {
        LOG_ERROR(Render_Vulkan, "FSR 3: the swapchain wasn't made ({})", why);
        Fsr3::FrameGenFailed();
        return;
    }
    LOG_ERROR(Render_Vulkan,
              "DLSS frame generation: Streamline couldn't make the swapchain ({}), frame "
              "generation off for this session",
              why);
    g_swapchain.create = nullptr;
    g_swapchain.destroy = nullptr;
    g_swapchain.get_images = nullptr;
    g_swapchain.acquire = nullptr;
    g_fg_ok = false;
}

u64 CurrentFrame() {
    return g_frame.load(std::memory_order_acquire);
}

u64 FrameFlipped() {
    const u64 frame = g_frame.load(std::memory_order_relaxed);
    if (g_device_ok) {
        // The frame's commands are all recorded: its render submit ends here.
        Marker(sl::PCLMarker::eRenderSubmitEnd, frame);
        ApplyOptions(g_tagged_frame.load(std::memory_order_relaxed) == frame);
        if (g_fg_applied != 0 && g_fg_applied != ~0u && (++g_fg_frames_on % 3000) == 0) {
            LogFrameGenState();
        }
    }
    g_frame.store(frame + 1, std::memory_order_release);
    return frame;
}

void GameFrameSubmitted() {
    if (!g_reflex_ok) {
        return;
    }
    // Counts game flips like FrameFlipped does, one stage earlier: the game thread's frame.
    static std::atomic<u64> sim_frame{1};
    const u64 frame = sim_frame.fetch_add(1, std::memory_order_relaxed);
    // Counted with FSR 3 too: back on DLSS these frames must still match the flips' count.
    if (Fsr3::Active()) {
        return;
    }
    Marker(sl::PCLMarker::eSimulationEnd, frame);
    Marker(sl::PCLMarker::eRenderSubmitStart, frame);
    // Reflex holds the game's next frame back (on the game's own thread, before it reads input
    // again) until it can start late enough to keep the queue to the GPU short.
    if (sl::FrameToken* token = Token(frame + 1)) {
        g_api.reflex_sleep(*token);
    }
    Marker(sl::PCLMarker::eSimulationStart, frame + 1);
}

void PresentMarker(u64 frame, bool start) {
    Marker(start ? sl::PCLMarker::ePresentStart : sl::PCLMarker::ePresentEnd, frame);
}

void TagFrameGenInputs(vk::CommandBuffer cmdbuf, const EvalImage& depth, const EvalImage& motion,
                       const EvalImage* hudless) {
    if (!g_fg_ok || g_fg_frames.load(std::memory_order_relaxed) == 0 || Fsr3::Active()) {
        return;
    }
    const u64 frame = CurrentFrame();
    sl::FrameToken* token = Token(frame);
    if (!token) {
        return;
    }
    sl::Resource res_depth = MakeResource(depth);
    sl::Resource res_motion = MakeResource(motion);
    sl::SubresourceRange depth_range{};
    depth_range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    depth_range.levelCount = 1;
    depth_range.layerCount = 1;
    res_depth.next = &depth_range;
    // Copied by Streamline into this command buffer: the game reuses these images next frame.
    std::array<sl::ResourceTag, 3> tags{
        sl::ResourceTag{&res_depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow},
        sl::ResourceTag{&res_motion, sl::kBufferTypeMotionVectors,
                        sl::ResourceLifecycle::eOnlyValidNow},
        sl::ResourceTag{},
    };
    u32 count = 2;
    sl::Resource res_hudless{};
    if (hudless) {
        res_hudless = MakeResource(*hudless);
        tags[2] = sl::ResourceTag{&res_hudless, sl::kBufferTypeHUDLessColor,
                                  sl::ResourceLifecycle::eOnlyValidNow};
        count = 3;
    }
    const sl::Result r = g_api.set_tag_for_frame(
        *token, sl::ViewportHandle{0u}, tags.data(), count,
        reinterpret_cast<sl::CommandBuffer*>(static_cast<VkCommandBuffer>(cmdbuf)));
    if (r == sl::Result::eOk) {
        g_tagged_frame.store(frame, std::memory_order_relaxed);
    } else {
        static u32 failures = 0;
        if (++failures <= 8) {
            LOG_ERROR(Render_Vulkan, "DLSS frame generation: slSetTagForFrame failed ({})",
                      static_cast<int>(r));
        }
    }
}

PFN_vkQueuePresentKHR PresentFunction(SwapchainOwner owner) {
    if (owner == SwapchainOwner::Fsr3) {
        return Fsr3::PresentFunction();
    }
    return g_device_ok ? g_api.present : nullptr;
}

void Shutdown() {
    g_ready.store(false, std::memory_order_relaxed);
    Fsr3::Shutdown();
    if (!g_initialized) {
        return;
    }
    g_ready.store(false, std::memory_order_relaxed);
    if (g_device_ok && g_evaluated) {
        g_api.free_resources(sl::kFeatureDLSS, sl::ViewportHandle{0u});
    }
    if (g_fg_ok) {
        g_api.free_resources(sl::kFeatureDLSS_G, sl::ViewportHandle{0u});
    }
    g_api.shutdown();
    g_initialized = false;
    g_device_ok = false;
    LOG_INFO(Render_Vulkan, "DLSS: shut down after {} frames ({} failed)", g_evaluated, g_failed);
}

u32 PresetFromName(std::string_view name) {
    // auto, j, k, l, m, e (the older CNN model, lighter on the GPU) or a preset's number
    // (sl::DLSSPreset).
    if (name == "e" || name == "E") {
        return 5u;
    }
    if (name.size() == 1 && name[0] >= 'j' && name[0] <= 'm') {
        return 10u + static_cast<u32>(name[0] - 'j');
    }
    if (name.size() == 1 && name[0] >= 'J' && name[0] <= 'M') {
        return 10u + static_cast<u32>(name[0] - 'J');
    }
    const int number = std::atoi(std::string{name}.c_str());
    return (number >= 10 && number <= 13) || number == 5 ? static_cast<u32>(number) : 0u;
}

float SharpnessFromName(std::string_view name) {
    return name == "low"      ? 0.25f
           : name == "medium" ? 0.5f
           : name == "high"   ? 0.8f
                              : 0.0f;
}

bool Evaluate(vk::CommandBuffer cmdbuf, const EvalImage& color, const EvalImage& motion,
              const EvalImage& depth, const EvalImage& output, float jitter_x, float jitter_y,
              bool reset) {
    if (g_history_reset.exchange(false, std::memory_order_relaxed)) {
        reset = true;
    }
    if (Fsr3::Active()) {
        return Fsr3::Evaluate(cmdbuf, color, motion, depth, output, jitter_x, jitter_y, reset);
    }
    if (!g_device_ok) {
        return false;
    }
    // The GPU-order frame, the same one frame generation's tags and Reflex's markers use.
    const u64 frame = CurrentFrame();
    const sl::ViewportHandle viewport{0u};
    // The DLSS model (g_preset, PC settings), 0 = NVIDIA's default for the mode.
    const u32 preset = g_preset.load(std::memory_order_relaxed);
    // Set again when the mode (PC settings) or the game's render size (it follows the mode while
    // playing) changes too.
    const Mode mode = LiveMode();
    if (preset != g_options_preset || output.width != g_options_width ||
        output.height != g_options_height || mode != g_options_mode ||
        color.width != g_options_in_width || color.height != g_options_in_height) {
        g_options_nofit = false;
        sl::DLSSOptions options{};
        switch (mode) {
        case Mode::Quality:
            options.mode = sl::DLSSMode::eMaxQuality;
            break;
        case Mode::Balanced:
            options.mode = sl::DLSSMode::eBalanced;
            break;
        case Mode::Performance:
            options.mode = sl::DLSSMode::eMaxPerformance;
            break;
        case Mode::UltraPerformance:
            options.mode = sl::DLSSMode::eUltraPerformance;
            break;
        default:
            options.mode = sl::DLSSMode::eDLAA;
            break;
        }
        options.outputWidth = output.width;
        options.outputHeight = output.height;
        if (output.width == color.width && output.height == color.height) {
            options.mode = sl::DLSSMode::eDLAA;
        } else if (g_api.dlss_get_optimal) {
            // The input size is the game's, not the mode's optimal one (quality = the game's own
            // 1080p into a 1440p window, a 0.75 ratio): the first mode whose render range holds
            // it, as axylpup's fork does.
            constexpr std::array modes{sl::DLSSMode::eMaxQuality, sl::DLSSMode::eUltraQuality,
                                       sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance,
                                       sl::DLSSMode::eUltraPerformance};
            const sl::DLSSMode wanted = options.mode;
            bool fits = false;
            for (const sl::DLSSMode m : modes) {
                sl::DLSSOptions probe = options;
                probe.mode = m;
                sl::DLSSOptimalSettings opt{};
                if (g_api.dlss_get_optimal(probe, opt) != sl::Result::eOk) {
                    continue;
                }
                if (opt.renderWidthMin <= color.width && color.width <= opt.renderWidthMax &&
                    opt.renderHeightMin <= color.height && color.height <= opt.renderHeightMax) {
                    // The wanted mode if it holds the size, else the first that does.
                    if (!fits || m == wanted) {
                        options.mode = m;
                    }
                    fits = true;
                }
            }
            if (!fits) {
                // NGX takes the options and then fails every evaluate (0xbad00005, invalid
                // parameter) with nothing written to the output: a black picture (854x480 into
                // 1920x1080 after the opening cutscene, 11-21). The game's own resolve instead,
                // until its render size is fitted to the output (RefitDlssRenderSize).
                if (!g_options_nofit) {
                    LOG_WARNING(Render_Vulkan,
                                "DLSS: no mode takes {}x{} into {}x{}, the game's own picture "
                                "until the render size fits",
                                color.width, color.height, output.width, output.height);
                }
                g_options_nofit = true;
                g_options_preset = preset;
                g_options_width = output.width;
                g_options_height = output.height;
                g_options_mode = mode;
                g_options_in_width = color.width;
                g_options_in_height = color.height;
                return false;
            }
        }
        g_options_nofit = false;
        options.qualityPreset = static_cast<sl::DLSSPreset>(preset);
        options.ultraQualityPreset = static_cast<sl::DLSSPreset>(preset);
        options.balancedPreset = static_cast<sl::DLSSPreset>(preset);
        options.performancePreset = static_cast<sl::DLSSPreset>(preset);
        options.ultraPerformancePreset = static_cast<sl::DLSSPreset>(preset);
        options.dlaaPreset = static_cast<sl::DLSSPreset>(preset);
        options.colorBuffersHDR = sl::Boolean::eFalse; // The tonemapped frame.
        options.preExposure = 1.0f;
        options.exposureScale = 1.0f;
        options.useAutoExposure = sl::Boolean::eFalse;
        options.alphaUpscalingEnabled = sl::Boolean::eFalse;
        if (const sl::Result r = g_api.dlss_set_options(viewport, options);
            r != sl::Result::eOk) {
            ++g_failed;
            LOG_ERROR(Render_Vulkan, "DLSS: slDLSSSetOptions failed ({})", static_cast<int>(r));
            return false;
        }
        g_options_preset = preset;
        g_options_width = output.width;
        g_options_height = output.height;
        g_options_mode = mode;
        g_options_in_width = color.width;
        g_options_in_height = color.height;
        LOG_INFO(Render_Vulkan, "DLSS: mode {} {}x{} -> {}x{}, preset {}",
                 static_cast<u32>(options.mode), color.width, color.height, output.width,
                 output.height, preset);
        reset = true;
    } else if (g_options_nofit) {
        return false;
    }

    // A long gap (loading screen, menu, DLSS just switched on) starts a new history.
    const auto now = std::chrono::steady_clock::now();
    if (g_evaluated == 0 || now - g_last_eval > std::chrono::milliseconds{250}) {
        reset = true;
    }
    g_last_eval = now;

    if (g_evaluated == 0) {
        // Logged at once: a crash in the first evaluate shows here.
        LOG_INFO(Render_Vulkan, "DLSS: first evaluate, {}x{} into {}x{}", color.width, color.height,
                 output.width, output.height);
        Common::Log::Flush();
    }
    sl::FrameToken* token = nullptr;
    const u32 frame_index = static_cast<u32>(frame);
    if (g_api.get_new_frame_token(token, &frame_index) != sl::Result::eOk || !token) {
        ++g_failed;
        return false;
    }

    sl::Constants c{};
    sl::float4x4 identity{};
    for (u32 r = 0; r < 4; ++r) {
        identity.row[r] = sl::float4(r == 0 ? 1.0f : 0.0f, r == 1 ? 1.0f : 0.0f,
                                     r == 2 ? 1.0f : 0.0f, r == 3 ? 1.0f : 0.0f);
    }
    // The camera isn't read by DLSS super resolution; sane values keep its checks quiet.
    c.cameraViewToClip = identity;
    c.clipToCameraView = identity;
    c.clipToLensClip = identity;
    c.clipToPrevClip = identity;
    c.prevClipToClip = identity;
    c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    c.cameraPos = sl::float3(0.0f, 0.0f, 0.0f);
    c.cameraUp = sl::float3(0.0f, 1.0f, 0.0f);
    c.cameraRight = sl::float3(1.0f, 0.0f, 0.0f);
    c.cameraFwd = sl::float3(0.0f, 0.0f, 1.0f);
    c.cameraNear = 0.1f;
    c.cameraFar = 10000.0f;
    c.cameraFOV = 1.0f;
    c.cameraAspectRatio = static_cast<float>(output.width) / static_cast<float>(output.height);
    c.jitterOffset = sl::float2(jitter_x, jitter_y);
    // The game's vectors are screen UV, current minus previous; DLSS wants the way back.
    c.mvecScale = sl::float2(-1.0f, -1.0f);
    c.depthInverted = sl::Boolean::eTrue; // Reversed Z.
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    if (g_api.set_constants(c, *token, viewport) != sl::Result::eOk) {
        ++g_failed;
        return false;
    }

    sl::Resource res_color = MakeResource(color);
    sl::Resource res_motion = MakeResource(motion);
    sl::Resource res_depth = MakeResource(depth);
    sl::Resource res_output = MakeResource(output);
    sl::SubresourceRange depth_range{};
    depth_range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    depth_range.baseMipLevel = 0;
    depth_range.levelCount = 1;
    depth_range.baseArrayLayer = 0;
    depth_range.layerCount = 1;
    res_depth.next = &depth_range;

    sl::ResourceTag tag_depth{&res_depth, sl::kBufferTypeDepth,
                              sl::ResourceLifecycle::eValidUntilEvaluate};
    sl::ResourceTag tag_motion{&res_motion, sl::kBufferTypeMotionVectors,
                               sl::ResourceLifecycle::eValidUntilEvaluate};
    sl::ResourceTag tag_color{&res_color, sl::kBufferTypeScalingInputColor,
                              sl::ResourceLifecycle::eValidUntilEvaluate};
    sl::ResourceTag tag_output{&res_output, sl::kBufferTypeScalingOutputColor,
                               sl::ResourceLifecycle::eValidUntilEvaluate};
    const sl::BaseStructure* inputs[] = {&viewport, &tag_depth, &tag_motion, &tag_color,
                                         &tag_output};
    const sl::Result r = g_api.evaluate_feature(
        sl::kFeatureDLSS, *token, inputs, static_cast<u32>(std::size(inputs)),
        reinterpret_cast<sl::CommandBuffer*>(static_cast<VkCommandBuffer>(cmdbuf)));
    if (r != sl::Result::eOk) {
        if (++g_failed <= 8) {
            LOG_ERROR(Render_Vulkan, "DLSS: slEvaluateFeature failed ({})", static_cast<int>(r));
        }
        return false;
    }
    ++g_evaluated;
    return true;
}


} // namespace Render::Vk::Dlss
