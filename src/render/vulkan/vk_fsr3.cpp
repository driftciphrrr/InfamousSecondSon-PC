// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// AMD FSR through the FFX API of AMD's FSR SDK 2.4 (vk_fsr3.h): FSR 4 upscaling where the GPU and
// driver have it (RX 7000/9000 and others the SDK lists, Adrenalin 26.10.1 or later for Vulkan),
// FSR 3.1 elsewhere; AMD's loader picks. Only AMD's MIT-licensed headers are compiled in; the
// DLLs are loaded at run time, so the exe starts without them.

#include <algorithm>
#include <chrono>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>
#include <fmt/format.h>

// First: vk_common.h sets up Vulkan (its beta extensions) before the FFX headers include it.
#include "render/vulkan/vk_fsr3.h"

#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_framegeneration.h>
#include <ffx_upscale.h>
#include <vk/ffx_api_framegeneration_vk.h>
#include <vk/ffx_api_vk.h>

#include "common/logging/log.h"
#include "render/game_menu.h"

namespace Render::Vk::Fsr3 {

namespace {

HMODULE g_module{};
ffxFunctions g_ffx{};
bool g_loaded = false;
bool g_ready = false;
VkDevice g_device{};
VkPhysicalDevice g_physical{};
VkInstance g_instance{};
PFN_vkGetDeviceProcAddr g_gdpa{};

/// What FFX loads its Vulkan functions with: the device's, else the instance's (it asked for
/// functions the device lookup returns null for and called one: a crash at its first context,
/// 11-02). Names found nowhere are logged once each.
PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    if (const PFN_vkVoidFunction fn = g_gdpa(device, name)) {
        return fn;
    }
    // Extension names of functions core since Vulkan 1.1-1.3 (vkGetBufferMemoryRequirements2KHR
    // was the null one): the device only answers to the core name unless the extension is on.
    const std::string_view view{name};
    for (const std::string_view suffix : {"KHR", "EXT"}) {
        if (view.ends_with(suffix)) {
            const std::string core{view.substr(0, view.size() - suffix.size())};
            if (const PFN_vkVoidFunction fn = g_gdpa(device, core.c_str())) {
                return fn;
            }
        }
    }
    // Physical device queries only: for a device function the instance hands out the loader's
    // trampoline, which calls null when the device doesn't have it.
    if (view.find("PhysicalDevice") != std::string_view::npos) {
        if (const PFN_vkVoidFunction fn =
                VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(g_instance, name)) {
            return fn;
        }
    }
    static std::mutex logged_mutex;
    std::scoped_lock lock{logged_mutex};
    static std::vector<std::string> logged;
    if (std::ranges::find(logged, name) == logged.end() && logged.size() < 64) {
        logged.emplace_back(name);
        LOG_WARNING(Render_Vulkan, "FSR 3: Vulkan function {} not available", name);
    }
    return nullptr;
}

ffxContext g_upscale{};
VkExtent2D g_upscale_size{};
u64 g_evaluated = 0;
u64 g_failed = 0;
std::chrono::steady_clock::time_point g_last_eval{};

/// Frame generation: FFX's swapchain context, its functions, and the generation context. Their
/// calls are made under g_fg_mutex (the draw thread prepares, the presenter configures).
std::mutex g_fg_mutex;
bool g_fg_ok = false;
/// Frame generation's queues were placed on this GPU: it can run here, even after it failed.
bool g_fg_supported = false;
ffxContext g_swapchain_ctx{};
ffxContext g_fg{};
VkSwapchainKHR g_ffx_swapchain{};
VkExtent2D g_fg_size{};
VkFormat g_fg_format{};
VkFormat g_swapchain_format{}; ///< The FFX swapchain's, what frames are generated in.
ffxQueryDescSwapchainReplacementFunctionsVK g_replacement{};
Dlss::SwapchainFunctions g_swapchain_fns{};
VkQueueInfoFFXAPI g_game_queue{}, g_compute_queue{}, g_present_queue{}, g_acquire_queue{};
std::mutex* g_present_queue_mutex{};
thread_local bool t_holds_present_queue = false;

/// FFX's submits to our present queue (its "game queue"), from its threads or inside our present.
VkResult GameQueueSubmit(uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    if (t_holds_present_queue || !g_present_queue_mutex) {
        return VULKAN_HPP_DEFAULT_DISPATCHER.vkQueueSubmit(g_game_queue.queue, count, submits, fence);
    }
    std::scoped_lock lock{*g_present_queue_mutex};
    return VULKAN_HPP_DEFAULT_DISPATCHER.vkQueueSubmit(g_game_queue.queue, count, submits, fence);
}
u64 g_fg_id = 0; ///< Frame generation's frame id: one more for each frame prepared.
/// Frames prepared and not presented yet: the draw scheduler tick of their work, and their id.
std::deque<std::pair<u64, u64>> g_prepared;
u32 g_fg_misses = 0; ///< Game frames presented in a row without a prepare of their own.
u64 g_configured = 0;
u64 g_fg_frames_on = 0;
bool g_fg_was_on = false;
std::chrono::steady_clock::time_point g_last_prepare{};

std::filesystem::path ExeDir() {
    std::wstring buf(MAX_PATH, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) {
        return {};
    }
    buf.resize(n);
    return std::filesystem::path{buf}.parent_path();
}

void OnMessage(uint32_t type, const wchar_t* message) {
    std::string text;
    for (const wchar_t* c = message; c && *c; ++c) {
        text.push_back(*c < 128 ? static_cast<char>(*c) : '?');
    }
    if (type == FFX_API_MESSAGE_TYPE_ERROR) {
        LOG_ERROR(Render_Vulkan, "FSR 3: {}", text);
    } else {
        LOG_WARNING(Render_Vulkan, "FSR 3: {}", text);
    }
}

bool DebugChecks() {
    static const bool on = [] {
        const char* v = std::getenv("INFAMOUS_FSR3_DEBUG");
        return v && v[0] == '1';
    }();
    return on;
}

/// INFAMOUS_FSR3_JITTER = -1 passes the jitter mirrored (for telling which sign is right).
float JitterSign() {
    static const float sign = [] {
        const char* v = std::getenv("INFAMOUS_FSR3_JITTER");
        return v && v[0] == '-' ? -1.0f : 1.0f;
    }();
    return sign;
}

FfxApiResource MakeResource(const Dlss::EvalImage& image, u32 state, u32 usage) {
    FfxApiResource res{};
    res.resource = static_cast<void*>(static_cast<VkImage>(image.image));
    res.state = state;
    res.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    res.description.format = ffxApiGetSurfaceFormatVK(static_cast<VkFormat>(image.format));
    res.description.width = image.width;
    res.description.height = image.height;
    res.description.depth = 1;
    res.description.mipCount = 1;
    res.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    res.description.usage = usage;
    return res;
}

ffxCreateBackendVKDesc BackendDesc() {
    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext.vkDevice = g_device;
    backend.deviceContext.vkPhysicalDevice = g_physical;
    backend.deviceContext.vkDeviceProcAddr = &GetDeviceProcAddr;
    return backend;
}

/// The upscaler AMD's loader picked for this GPU and driver ("FSR 4.1.2", "FSR 3.1.5"...): shown in
/// PC settings and logged, the one way to tell FSR 4 from the FSR 3.1 fallback.
std::mutex g_provider_mutex;
std::string g_provider_name;

std::string QueryProviderName(ffxContext& context) {
    ffxQueryGetProviderVersion query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (g_ffx.Query(&context, &query.header) != FFX_API_RETURN_OK || !query.versionName) {
        return {};
    }
    return query.versionName;
}

// Camera values the game doesn't hand over: FSR uses them for depth-based heuristics only. With
// reversed Z (DEPTH_INVERTED) FFX takes them swapped: "near" is the far plane.
constexpr float CameraNear = 10000.0f;
constexpr float CameraFar = 0.1f;
constexpr float CameraFovY = 1.0f;

/// Contexts replaced by one of a new size: destroyed RetireFrames upscales later, when the GPU
/// (and FFX's present thread) are done with them. Destroyed at once, the next upscale crashed
/// inside FFX right after a 720p -> 1080p re-make (11-02).
constexpr u64 RetireFrames = 16;
std::vector<std::pair<ffxContext, u64>> g_retired;
std::mutex g_retired_mutex;
u64 g_upscale_frames = 0;

void Retire(ffxContext& context) {
    if (context) {
        std::scoped_lock lock{g_retired_mutex};
        g_retired.emplace_back(context, g_upscale_frames + RetireFrames);
        context = nullptr;
    }
}

void DestroyRetired(bool all) {
    std::scoped_lock lock{g_retired_mutex};
    std::erase_if(g_retired, [all](auto& retired) {
        if (!all && retired.second > g_upscale_frames) {
            return false;
        }
        g_ffx.DestroyContext(&retired.first, nullptr);
        return true;
    });
}

/// At least the window's size, so the game's first smaller frames (loading, 720p before the
/// upscale output exists) don't make a context that has to be re-made.
VkExtent2D AtLeastWindow(VkExtent2D size) {
    const u64 window = Dlss::g_window_extent.load(std::memory_order_relaxed);
    return {std::max(size.width, static_cast<u32>(window >> 32)),
            std::max(size.height, static_cast<u32>(window & 0xFFFFFFFF))};
}

bool MakeUpscaleContext(VkExtent2D size) {
    Retire(g_upscale);
    size = AtLeastWindow(size);
    ffxCreateBackendVKDesc backend = BackendDesc();
    // The API version built against: without it the loader keeps to what older builds had.
    ffxCreateContextDescUpscaleVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    version.header.pNext = &backend.header;
    version.version = FFX_UPSCALER_VERSION;
    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &version.header;
    // The frame is tonemapped sRGB (the dispatch says which curve): FSR 4 wants that known when
    // its context is made.
    desc.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE |
                 (DebugChecks() ? FFX_UPSCALE_ENABLE_DEBUG_CHECKING : 0u);
    // The game renders at most the window size (native).
    desc.maxRenderSize = {size.width, size.height};
    desc.maxUpscaleSize = {size.width, size.height};
    desc.fpMessage = &OnMessage;
    if (const ffxReturnCode_t r = g_ffx.CreateContext(&g_upscale, &desc.header, nullptr);
        r != FFX_API_RETURN_OK) {
        LOG_ERROR(Render_Vulkan, "FSR 3: upscaling context for {}x{} not made ({})", size.width,
                  size.height, r);
        g_upscale = nullptr;
        return false;
    }
    g_upscale_size = size;
    std::string provider = QueryProviderName(g_upscale);
    if (provider.empty()) {
        provider = "FSR";
    }
    LOG_INFO(Render_Vulkan, "FSR: {} upscaling to {}x{}", provider, size.width, size.height);
    {
        std::scoped_lock lock{g_provider_mutex};
        g_provider_name = std::move(provider);
    }
    return true;
}

// Frame generation ---------------------------------------------------------------------------

bool ConfigureFrameGen(bool on, u64 id);

/// The generation context's dispatches: the prepare (draw thread) and the generation (FFX's
/// present thread). Racing, the prepare read a resource slot at index -1 and crashed (11-03; not
/// with FFX's debug checks slowing it down).
std::mutex g_fg_dispatch_mutex;

ffxReturnCode_t GenerateFrame(ffxDispatchDescFrameGeneration* params, void* user) {
    std::scoped_lock lock{g_fg_dispatch_mutex};
    return g_ffx.Dispatch(static_cast<ffxContext*>(user), &params->header);
}

bool MakeFrameGenContext(VkExtent2D size, VkFormat format) {
    Retire(g_fg);
    ffxCreateBackendVKDesc backend = BackendDesc();
    ffxCreateContextDescFrameGeneration desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    desc.header.pNext = &backend.header;
    desc.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED |
                 (DebugChecks() ? FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING : 0u);
    desc.displaySize = {size.width, size.height};
    desc.maxRenderSize = {size.width, size.height};
    desc.backBufferFormat = ffxApiGetSurfaceFormatVK(format);
    if (const ffxReturnCode_t r = g_ffx.CreateContext(&g_fg, &desc.header, nullptr);
        r != FFX_API_RETURN_OK) {
        LOG_ERROR(Render_Vulkan, "FSR 3: frame generation context for {}x{} not made ({})",
                  size.width, size.height, r);
        g_fg = nullptr;
        return false;
    }
    g_fg_size = size;
    g_fg_format = format;
    FfxApiEffectMemoryUsage usage{};
    ffxQueryDescFrameGenerationGetGPUMemoryUsage query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
    query.gpuMemoryUsageFrameGeneration = &usage;
    g_ffx.Query(&g_fg, &query.header);
    LOG_INFO(Render_Vulkan, "FSR 3: frame generation at {}x{}, {} MB of GPU memory", size.width,
             size.height, usage.totalUsageInBytes >> 20);
    return true;
}

VkResult VKAPI_CALL CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* info,
                                    const VkAllocationCallbacks* allocator,
                                    VkSwapchainKHR* swapchain) {
    std::scoped_lock lock{g_fg_mutex};
    if (g_swapchain_ctx) {
        // Made again (resize, HDR): through the context, which stays.
        const VkResult r = g_replacement.pOutCreateSwapchainFFXAPI(device, info, allocator,
                                                                   swapchain, g_swapchain_ctx);
        if (r == VK_SUCCESS) {
            g_ffx_swapchain = *swapchain;
            g_swapchain_format = info->imageFormat;
        }
        return r;
    }
    ffxCreateContextDescFrameGenerationSwapChainVK desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;
    desc.physicalDevice = g_physical;
    desc.device = device;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    desc.swapchain = &made;
    desc.allocator = const_cast<VkAllocationCallbacks*>(allocator);
    desc.createInfo = *info;
    desc.gameQueue = g_game_queue;
    desc.asyncComputeQueue = g_compute_queue;
    desc.presentQueue = g_present_queue;
    desc.imageAcquireQueue = g_acquire_queue;
    if (const ffxReturnCode_t r = g_ffx.CreateContext(&g_swapchain_ctx, &desc.header, nullptr);
        r != FFX_API_RETURN_OK) {
        LOG_ERROR(Render_Vulkan, "FSR 3: frame generation swapchain not made ({})", r);
        g_swapchain_ctx = nullptr;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    g_replacement = {};
    g_replacement.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
    g_ffx.Query(&g_swapchain_ctx, &g_replacement.header);
    if (!g_replacement.pOutCreateSwapchainFFXAPI || !g_replacement.pOutDestroySwapchainFFXAPI ||
        !g_replacement.pOutGetSwapchainImagesKHR || !g_replacement.pOutAcquireNextImageKHR ||
        !g_replacement.pOutQueuePresentKHR) {
        LOG_ERROR(Render_Vulkan, "FSR 3: the frame generation swapchain has no functions");
        g_ffx.DestroyContext(&g_swapchain_ctx, nullptr);
        g_swapchain_ctx = nullptr;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    g_ffx_swapchain = made;
    g_swapchain_format = info->imageFormat;
    // FFX's presenter thread spun for its pacing and fences: 60-66% of a core on a 4-core laptop
    // (11-03 log), taken from the draw threads that set the frame rate. Sleep then spin briefly,
    // and wait on fences.
    FfxApiSwapchainFramePacingTuning tuning{};
    tuning.safetyMarginInMs = 0.1f;
    tuning.varianceFactor = 0.1f;
    tuning.allowHybridSpin = true;
    tuning.hybridSpinTime = 2;
    tuning.allowWaitForSingleObjectOnFence = true;
    ffxConfigureDescFrameGenerationSwapChainKeyValueVK pacing{};
    pacing.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_VK;
    pacing.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
    pacing.ptr = &tuning;
    if (g_ffx.Configure(&g_swapchain_ctx, &pacing.header) != FFX_API_RETURN_OK) {
        LOG_WARNING(Render_Vulkan, "FSR 3: frame pacing tuning not taken (presenter spins)");
    }
    *swapchain = made;
    LOG_INFO(Render_Vulkan, "FSR 3: frame generation swapchain {}x{}", info->imageExtent.width,
             info->imageExtent.height);
    return VK_SUCCESS;
}

void VKAPI_CALL DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain,
                                 const VkAllocationCallbacks* allocator) {
    std::scoped_lock lock{g_fg_mutex};
    if (g_swapchain_ctx && g_replacement.pOutDestroySwapchainFFXAPI) {
        g_replacement.pOutDestroySwapchainFFXAPI(device, swapchain, allocator, g_swapchain_ctx);
    }
    if (swapchain == g_ffx_swapchain) {
        g_ffx_swapchain = VK_NULL_HANDLE;
    }
    // Given up for good (a remake keeps it: Swapchain::Create): the generation context that
    // presented through it, then the swapchain context, as Shutdown does. Kept, the next
    // CreateSwapchain remade the destroyed swapchain in place through the old context and FFX
    // read freed memory (the V-Sync crash of 11-16; frame generation off and on again too).
    // The device is idle here (Swapchain::Destroy waited).
    if (g_fg) {
        std::scoped_lock dispatch_lock{g_fg_dispatch_mutex};
        g_ffx.DestroyContext(&g_fg, nullptr);
        g_fg = nullptr;
    }
    if (g_swapchain_ctx) {
        g_ffx.DestroyContext(&g_swapchain_ctx, nullptr);
        g_swapchain_ctx = nullptr;
    }
    g_replacement = {};
    g_prepared.clear();
    g_fg_misses = 0;
    g_fg_was_on = false;
    g_swapchain_format = VK_FORMAT_UNDEFINED;
    Dlss::g_frames_shown_per_frame.store(1, std::memory_order_relaxed);
}

VkResult VKAPI_CALL GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count,
                                       VkImage* images) {
    return g_replacement.pOutGetSwapchainImagesKHR(device, swapchain, count, images);
}

VkResult VKAPI_CALL AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                     VkSemaphore semaphore, VkFence fence, uint32_t* index) {
    return g_replacement.pOutAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence,
                                                 index);
}

VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* info) {
    return g_replacement.pOutQueuePresentKHR(queue, info);
}

} // Anonymous namespace

std::string ProviderName() {
    std::scoped_lock lock{g_provider_mutex};
    return g_provider_name;
}

bool Wanted() {
    static const bool wanted = [] {
        const char* v = std::getenv("INFAMOUS_UPSCALER");
        return v && std::strcmp(v, "fsr3") == 0;
    }();
    return wanted;
}

void SetActive(bool active) {
    active = active && g_ready;
    if (g_active.exchange(active, std::memory_order_relaxed) != active) {
        Dlss::g_history_reset.store(true, std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan, "Upscaler: {}", active ? "FSR 3" : "not FSR 3");
    }
}

bool Ready() {
    return g_ready;
}

bool FrameGenOn() {
    return g_fg_ok && Active() && g_fg_user.load(std::memory_order_relaxed);
}

void BeforeSwapchainChange() {
    std::scoped_lock lock{g_fg_mutex};
    if (g_fg_was_on) {
        ConfigureFrameGen(false, g_fg_id);
    }
    g_prepared.clear();
    g_fg_misses = 0;
}

bool Startup() {
    static bool tried = false;
    if (tried) {
        return g_loaded;
    }
    tried = true;
    if (!Dlss::Enabled()) {
        return false;
    }
    const char* fg_env = std::getenv("INFAMOUS_FSR3_FG");
    g_fg_user.store(fg_env && fg_env[0] == '1', std::memory_order_relaxed);
    // AMD's loader, which loads the upscaler and frame generation DLLs from next to the exe.
    const auto dll = ExeDir() / DllName;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(dll, ec)) {
        LOG_WARNING(Render_Vulkan,
                    "FSR: {} not found, the game's own anti-aliasing stays (the DLLs come with "
                    "the build; put them next to the exe)",
                    dll.string());
        return false;
    }
    for (const char* effect :
         {"amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_framegeneration_vk.dll"}) {
        if (!std::filesystem::is_regular_file(ExeDir() / effect, ec)) {
            LOG_WARNING(Render_Vulkan, "FSR: {} not next to the exe", effect);
        }
    }
    g_module = LoadLibraryW(dll.wstring().c_str());
    if (!g_module) {
        LOG_ERROR(Render_Vulkan, "FSR 3: loading {} failed ({})", dll.string(), GetLastError());
        return false;
    }
    ffxLoadFunctions(&g_ffx, g_module);
    if (!g_ffx.CreateContext || !g_ffx.DestroyContext || !g_ffx.Configure || !g_ffx.Query ||
        !g_ffx.Dispatch) {
        LOG_ERROR(Render_Vulkan, "FSR 3: {} lacks the FFX API functions", dll.string());
        FreeLibrary(g_module);
        g_module = nullptr;
        return false;
    }
    g_loaded = true;
    LOG_INFO(Render_Vulkan, "FSR 3: {} loaded (frame generation {} at start)", dll.string(),
             g_fg_user.load(std::memory_order_relaxed) ? "on" : "off");
    return true;
}

bool Loaded() {
    return g_loaded;
}

Dlss::ExtraQueues RequiredQueues() {
    // FFX's swapchain: an async compute queue, a present queue and one that acquires images, all
    // of them used from its own threads.
    return g_loaded ? Dlss::ExtraQueues{.graphics = 3} : Dlss::ExtraQueues{};
}

bool DeviceCreated(vk::Instance instance, vk::PhysicalDevice physical_device, vk::Device device,
                   const Dlss::QueuePlacement& queues, vk::Queue present_queue) {
    if (!g_loaded) {
        return false;
    }
    g_instance = static_cast<VkInstance>(instance);
    g_device = static_cast<VkDevice>(device);
    g_physical = static_cast<VkPhysicalDevice>(physical_device);
    g_gdpa = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    if (!g_gdpa) {
        LOG_ERROR(Render_Vulkan, "FSR 3: no vkGetDeviceProcAddr");
        return false;
    }
    g_ready = true;
    LOG_INFO(Render_Vulkan, "FSR 3: ready");
    if (queues.fsr3_first != 0) {
        const auto queue = [&](u32 index) {
            return VkQueueInfoFFXAPI{
                .queue = static_cast<VkQueue>(device.getQueue(queues.family, index)),
                .familyIndex = queues.family,
                .submitFunc = nullptr,
            };
        };
        g_game_queue = {static_cast<VkQueue>(present_queue), queues.family, &GameQueueSubmit};
        g_compute_queue = queue(queues.fsr3_first);
        g_present_queue = queue(queues.fsr3_first + 1);
        g_acquire_queue = queue(queues.fsr3_first + 2);
        g_swapchain_fns.create = &CreateSwapchain;
        g_swapchain_fns.destroy = &DestroySwapchain;
        g_swapchain_fns.get_images = &GetSwapchainImages;
        g_swapchain_fns.acquire = &AcquireNextImage;
        g_fg_ok = true;
        g_fg_supported = true;
        LOG_INFO(Render_Vulkan, "FSR 3: frame generation ready (queues {}..{} of family {})",
                 queues.fsr3_first, queues.fsr3_first + 2, queues.family);
    } else {
        LOG_INFO(Render_Vulkan, "FSR 3: no frame generation, its queues don't fit this GPU's");
    }
    return true;
}

bool Evaluate(vk::CommandBuffer cmdbuf, const Dlss::EvalImage& color, const Dlss::EvalImage& motion,
              const Dlss::EvalImage& depth, const Dlss::EvalImage& output, float jitter_x,
              float jitter_y, bool reset) {
    if (!g_ready) {
        return false;
    }
    const VkExtent2D out_size{output.width, output.height};
    ++g_upscale_frames;
    DestroyRetired(false);
    // A larger context serves smaller sizes (render and output sizes are given each dispatch).
    if (!g_upscale || out_size.width > g_upscale_size.width ||
        out_size.height > g_upscale_size.height || color.width > g_upscale_size.width ||
        color.height > g_upscale_size.height) {
        if (!MakeUpscaleContext(out_size)) {
            ++g_failed;
            return false;
        }
        reset = true;
    }
    const auto now = std::chrono::steady_clock::now();
    const float delta_ms =
        g_evaluated == 0 ? 16.7f
                         : std::chrono::duration<float, std::milli>(now - g_last_eval).count();
    // A long gap (loading screen, menu, just switched on) starts a new history.
    if (g_evaluated == 0 || delta_ms > 250.0f) {
        reset = true;
    }
    g_last_eval = now;
    if (g_evaluated == 0) {
        LOG_INFO(Render_Vulkan, "FSR 3: first upscale, {}x{} into {}x{}", color.width,
                 color.height, output.width, output.height);
        Common::Log::Flush();
    }

    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = static_cast<void*>(static_cast<VkCommandBuffer>(cmdbuf));
    d.color = MakeResource(color, FFX_API_RESOURCE_STATE_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.depth = MakeResource(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ,
                           FFX_API_RESOURCE_USAGE_DEPTHTARGET);
    d.motionVectors =
        MakeResource(motion, FFX_API_RESOURCE_STATE_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.output =
        MakeResource(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
    d.jitterOffset = {jitter_x * JitterSign(), jitter_y * JitterSign()};
    // The game's vectors are screen UV, current minus previous; FSR wants pixels the way back.
    d.motionVectorScale = {-static_cast<float>(color.width), -static_cast<float>(color.height)};
    d.renderSize = {color.width, color.height};
    d.upscaleSize = {output.width, output.height};
    d.enableSharpening = false; // The composite's RCAS (dlss_sharpness) sharpens.
    d.sharpness = 0.0f;
    d.frameTimeDelta = delta_ms;
    d.preExposure = 1.0f;
    d.reset = reset;
    d.cameraNear = CameraNear;
    d.cameraFar = CameraFar;
    d.cameraFovAngleVertical = CameraFovY;
    d.viewSpaceToMetersFactor = 1.0f;
    // The tonemapped frame, sRGB encoded in a UNORM image.
    d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    if (const ffxReturnCode_t r = g_ffx.Dispatch(&g_upscale, &d.header); r != FFX_API_RETURN_OK) {
        if (++g_failed <= 8) {
            LOG_ERROR(Render_Vulkan, "FSR 3: upscale failed ({})", r);
        }
        return false;
    }
    if ((++g_evaluated % 6000) == 0) {
        LOG_INFO(Render_Vulkan, "FSR 3: {} frames upscaled, {} failed", g_evaluated, g_failed);
    }
    return true;
}

void TagFrameGenInputs(vk::CommandBuffer cmdbuf, const Dlss::EvalImage& depth,
                       const Dlss::EvalImage& motion, float jitter_x, float jitter_y, u64 tick) {
    if (!g_fg_ok) {
        return;
    }
    std::scoped_lock lock{g_fg_mutex};
    if (!g_swapchain_ctx || !g_ffx_swapchain) {
        return; // The swapchain isn't FFX's (yet, or now).
    }
    const u64 window = Dlss::g_window_extent.load(std::memory_order_relaxed);
    const VkExtent2D size{static_cast<u32>(window >> 32), static_cast<u32>(window & 0xFFFFFFFF)};
    if (size.width == 0 || size.height == 0) {
        return;
    }
    // The swapchain's format: FFX's own swapchain images are what it generates into.
    const VkFormat format = g_swapchain_format != VK_FORMAT_UNDEFINED ? g_swapchain_format
                                                                      : VK_FORMAT_B8G8R8A8_UNORM;
    if (!g_fg || size.width != g_fg_size.width || size.height != g_fg_size.height ||
        format != g_fg_format) {
        if (!MakeFrameGenContext(size, format)) {
            g_fg_ok = false;
            return;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    const float delta_ms =
        g_fg_id == 0 ? 16.7f
                              : std::chrono::duration<float, std::milli>(now - g_last_prepare).count();
    g_last_prepare = now;

    // Required since FSR 3.1.4; the game's camera isn't known here, so a neutral one.
    ffxDispatchDescFrameGenerationPrepareCameraInfo camera{};
    camera.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
    camera.cameraUp[1] = 1.0f;
    camera.cameraRight[0] = 1.0f;
    camera.cameraForward[2] = 1.0f;
    ffxDispatchDescFrameGenerationPrepare d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
    d.header.pNext = &camera.header;
    // Configured at the present of the frame this is in (BeforePresent), found by its tick: this
    // thread records the next frame before the last is presented, and configuring here made
    // FFX's present wait for work not submitted yet (a hang).
    const u64 id = ++g_fg_id;
    d.frameID = id;
    d.flags = 0;
    d.commandList = static_cast<void*>(static_cast<VkCommandBuffer>(cmdbuf));
    d.renderSize = {motion.width, motion.height};
    d.jitterOffset = {jitter_x * JitterSign(), jitter_y * JitterSign()};
    d.motionVectorScale = {-static_cast<float>(motion.width), -static_cast<float>(motion.height)};
    d.frameTimeDelta = delta_ms;
    d.cameraNear = CameraNear;
    d.cameraFar = CameraFar;
    d.cameraFovAngleVertical = CameraFovY;
    d.viewSpaceToMetersFactor = 1.0f;
    d.depth = MakeResource(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ,
                           FFX_API_RESOURCE_USAGE_DEPTHTARGET);
    d.motionVectors =
        MakeResource(motion, FFX_API_RESOURCE_STATE_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
    std::unique_lock dispatch_lock{g_fg_dispatch_mutex};
    const ffxReturnCode_t r = g_ffx.Dispatch(&g_fg, &d.header);
    dispatch_lock.unlock();
    if (r != FFX_API_RETURN_OK) {
        static u32 failures = 0;
        if (++failures <= 8) {
            LOG_ERROR(Render_Vulkan, "FSR 3: frame generation prepare failed ({})", r);
        }
        return;
    }
    if (g_prepared.size() == 8) {
        g_prepared.pop_front();
    }
    g_prepared.push_back({tick, id});
}

void BeforePresent(u64 ready_tick) {
    if (!g_fg_ok) {
        return;
    }
    std::scoped_lock lock{g_fg_mutex};
    if (!g_ffx_swapchain) {
        return; // Not FFX's swapchain now: Swapchain::ApplyLiveChanges makes it when wanted.
    }
    // The newest frame prepared in this frame's work; older ones were never presented.
    u64 id = 0;
    while (ready_tick != 0 && !g_prepared.empty() && g_prepared.front().first <= ready_tick) {
        id = g_prepared.front().second;
        g_prepared.pop_front();
    }
    // Generated frames only between frames FSR made (not menus, loading screens, movies or the
    // game's own anti-aliasing), and not in the pause menu (as DLSS's). A game frame now and then
    // has no prepare of its own (a screenshot made it happen every other frame): switched off and
    // on again for each, FFX freed what the GPU still wrote to and the device was lost (11-02).
    // So a miss keeps things as they are, and only 10 in a row switch it off.
    const bool paused = Render::GameMenu::pause_mode.load(std::memory_order_relaxed);
    const bool user_on = Dlss::g_user_on.load(std::memory_order_relaxed) && Active() &&
                         g_fg_user.load(std::memory_order_relaxed);
    if (id != 0) {
        g_fg_misses = 0;
        ConfigureFrameGen(!paused && user_on, id);
    } else if (g_fg_was_on && (paused || !user_on || ++g_fg_misses >= 10)) {
        ConfigureFrameGen(false, g_fg_id);
    }
}

namespace {

/// Under g_fg_mutex: frame generation on or off from the frame `id` on.
bool ConfigureFrameGen(bool on, u64 id) {
    if (!g_swapchain_ctx || !g_fg || !g_ffx_swapchain) {
        return false;
    }
    // No UI image of its own (the HUD is in the frame): registered empty each frame, as AMD's
    // sample does; left unregistered, its present read the UI slot at index -1 and crashed.
    ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceVK ui{};
    ui.header.type = FFX_API_CONFIGURE_DESC_TYPE_FGSWAPCHAIN_REGISTERUIRESOURCE_VK;
    ui.uiResource = FfxApiResource{};
    ui.flags = 0;
    g_ffx.Configure(&g_swapchain_ctx, &ui.header);
    ffxConfigureDescFrameGeneration c{};
    c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    c.swapChain = static_cast<void*>(g_ffx_swapchain);
    c.presentCallback = nullptr;
    c.presentCallbackUserContext = nullptr;
    c.frameGenerationCallback = &GenerateFrame;
    c.frameGenerationCallbackUserContext = &g_fg;
    c.frameGenerationEnabled = on;
    c.allowAsyncWorkloads = false;
    c.HUDLessColor = FfxApiResource{};
    c.flags = 0;
    c.onlyPresentGenerated = false;
    c.generationRect = {0, 0, static_cast<int32_t>(g_fg_size.width),
                        static_cast<int32_t>(g_fg_size.height)};
    c.frameID = id;
    if (const ffxReturnCode_t r = g_ffx.Configure(&g_fg, &c.header); r != FFX_API_RETURN_OK) {
        static u32 failures = 0;
        if (++failures <= 8) {
            LOG_ERROR(Render_Vulkan, "FSR 3: frame generation configure failed ({})", r);
        }
        return false;
    }
    ++g_configured;
    if (on != g_fg_was_on) {
        LOG_INFO(Render_Vulkan, "FSR 3: frame generation {}", on ? "on" : "off for now");
        g_fg_was_on = on;
    }
    Dlss::g_frames_shown_per_frame.store(on ? 2 : 1, std::memory_order_relaxed);
    if (on && (++g_fg_frames_on % 3000) == 0 && g_replacement.pOutGetLastPresentCountFFXAPI) {
        LOG_INFO(Render_Vulkan, "FSR 3: frame generation, {} presents after {} frames configured",
                 g_replacement.pOutGetLastPresentCountFFXAPI(g_ffx_swapchain), g_configured);
    }
    return true;
}

} // Anonymous namespace

bool FrameGenAvailable() {
    return g_fg_ok;
}

bool FrameGenSupported() {
    return g_fg_supported;
}

const Dlss::SwapchainFunctions& Swapchain() {
    return g_swapchain_fns;
}

PFN_vkQueuePresentKHR PresentFunction() {
    return g_swapchain_ctx ? &QueuePresent : nullptr;
}

void SetPresentQueueMutex(std::mutex* mutex) {
    g_present_queue_mutex = mutex;
}

PresentQueueHeld::PresentQueueHeld() {
    t_holds_present_queue = true;
}

PresentQueueHeld::~PresentQueueHeld() {
    t_holds_present_queue = false;
}

void FrameGenFailed() {
    LOG_ERROR(Render_Vulkan, "FSR 3: frame generation off for this session");
    // Not cleared: Swapchain::Destroy goes by its own copy, and FrameGenOn is false from here.
    g_fg_ok = false;
}

void Shutdown() {
    if (!g_loaded) {
        return;
    }
    std::scoped_lock lock{g_fg_mutex};
    if (g_fg) {
        g_ffx.DestroyContext(&g_fg, nullptr);
        g_fg = nullptr;
    }
    if (g_upscale) {
        g_ffx.DestroyContext(&g_upscale, nullptr);
        g_upscale = nullptr;
    }
    DestroyRetired(true);
    // After the generation context that presents through it; its swapchain went already
    // (Swapchain::Destroy, through the replacement function).
    if (g_swapchain_ctx) {
        g_ffx.DestroyContext(&g_swapchain_ctx, nullptr);
        g_swapchain_ctx = nullptr;
    }
    g_ready = false;
    LOG_INFO(Render_Vulkan, "FSR 3: shut down after {} frames ({} failed)", g_evaluated, g_failed);
}

} // namespace Render::Vk::Fsr3
