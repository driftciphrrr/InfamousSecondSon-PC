// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/static_vector.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/assert.h"
#include "common/debug.h"
#include "common/types.h"
#include "core/address_space.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "render/deferred_free.h"
#include "render/vram_blocks.h"
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_dlss.h"
#include "render/vulkan/vk_fsr3.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_platform.h"

#include <vk_mem_alloc.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace Render::Vk {

namespace {
/// GPU address ranges bound to and freed from objects (VK_EXT_device_address_binding_report).
struct AddressBinding {
    u64 base;
    u64 size;
    u64 handle;
    u32 object_type;
    bool bound;
    std::chrono::steady_clock::time_point when;
};
std::mutex g_binding_mutex;
std::array<AddressBinding, 32768> g_bindings{};
size_t g_binding_next = 0;

/// Every object's last event for each range it had, for the whole session: the 11-10/11 device
/// losses faulted at addresses none of the last 32768 events covered.
struct LastBinding {
    AddressBinding event;
    std::string name;
};
std::map<std::pair<u64, u64>, LastBinding> g_last_bindings;

VKAPI_ATTR VkBool32 VKAPI_CALL AddressBindingCallback(vk::DebugUtilsMessageSeverityFlagBitsEXT,
                                                      vk::DebugUtilsMessageTypeFlagsEXT,
                                                      const vk::DebugUtilsMessengerCallbackDataEXT* hpp_data,
                                                      void*) {
    const auto* data = reinterpret_cast<const VkDebugUtilsMessengerCallbackDataEXT*>(hpp_data);
    for (auto* next = static_cast<const VkBaseInStructure*>(data->pNext); next;
         next = next->pNext) {
        if (next->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT) {
            continue;
        }
        const auto* binding = reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(next);
        const bool has_object = data->objectCount > 0 && data->pObjects;
        const AddressBinding event{
            binding->baseAddress,
            binding->size,
            has_object ? data->pObjects[0].objectHandle : 0,
            has_object ? static_cast<u32>(data->pObjects[0].objectType) : 0,
            binding->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT,
            std::chrono::steady_clock::now()};
        const char* name = has_object ? data->pObjects[0].pObjectName : nullptr;
        std::scoped_lock lock{g_binding_mutex};
        g_bindings[g_binding_next] = event;
        g_binding_next = (g_binding_next + 1) % g_bindings.size();
        auto& last = g_last_bindings[{event.base, event.handle}];
        last.event = event;
        if (name && name[0] != '\0') {
            last.name = name;
        }
    }
    return VK_FALSE;
}

/// The last few events whose range holds `address`, newest first.
std::string DescribeBoundAddress(u64 address) {
    std::scoped_lock lock{g_binding_mutex};
    const auto now = std::chrono::steady_clock::now();
    std::string text;
    u32 found = 0;
    for (size_t i = 0; i < g_bindings.size() && found < 3; ++i) {
        const auto& b =
            g_bindings[(g_binding_next + g_bindings.size() - 1 - i) % g_bindings.size()];
        if (b.size == 0 || address < b.base || address >= b.base + b.size) {
            continue;
        }
        ++found;
        text += fmt::format("; {} {} {:#x} at {:#x}+{:#x} {} ms ago",
                            b.bound ? "BOUND to" : "FREED from",
                            vk::to_string(static_cast<vk::ObjectType>(b.object_type)), b.handle,
                            b.base, b.size,
                            std::chrono::duration_cast<std::chrono::milliseconds>(now - b.when)
                                .count());
    }
    // Whatever had the address in the whole session, newest first.
    std::vector<const LastBinding*> ever;
    for (const auto& [key, last] : g_last_bindings) {
        const auto& b = last.event;
        if (b.size != 0 && address >= b.base && address < b.base + b.size) {
            ever.push_back(&last);
        }
    }
    std::ranges::sort(ever, [](const LastBinding* a, const LastBinding* b) {
        return a->event.when > b->event.when;
    });
    if (ever.empty()) {
        text += "; never bound to any object this session";
    }
    for (size_t i = 0; i < ever.size() && i < 6; ++i) {
        const auto& b = ever[i]->event;
        text += fmt::format("; session: last {} {} {:#x} '{}' at {:#x}+{:#x} (+{:#x}) {} ms ago",
                            b.bound ? "BOUND to" : "FREED from",
                            vk::to_string(static_cast<vk::ObjectType>(b.object_type)), b.handle,
                            ever[i]->name, b.base, b.size, address - b.base,
                            std::chrono::duration_cast<std::chrono::milliseconds>(now - b.when)
                                .count());
    }
    return found ? text : "; no object bound there in the last 32768 events" + text;
}
} // Anonymous namespace

/// Diagnostic (INFAMOUS_DIAG_NO_ROBUST_BUFFERS=1): buffer reads and writes out of bounds are not
/// made safe, to measure what the checks cost the GPU. Out of bounds access may lose the device.
static bool DiagNoRobustBuffers() {
    static const bool on = [] {
        const char* env = std::getenv("INFAMOUS_DIAG_NO_ROBUST_BUFFERS");
        return env && env[0] == '1';
    }();
    return on;
}

namespace {

const Instance* current_instance{};

/// What each recent checkpoint marked, by its running number, to name them in the report.
struct NotedCheckpoint {
    std::atomic<u64> marker;
    std::atomic<u64> session;
    std::atomic<u64> detail;
    std::atomic<u64> extra;
};
constexpr u64 NumNotedCheckpoints = 1u << 14;
std::array<NotedCheckpoint, NumNotedCheckpoints> noted_checkpoints{};
std::atomic<u64> next_checkpoint{1};
thread_local CheckpointThread checkpoint_thread = CheckpointThread::Other;

constexpr u64 CheckpointNumberMask = (u64{1} << 48) - 1;

std::string_view CheckpointKindName(u64 marker) {
    switch (static_cast<CheckpointKind>(marker >> 56)) {
    case CheckpointKind::CommandBuffer:
        return "command buffer start";
    case CheckpointKind::Draw:
        return "draw";
    case CheckpointKind::DrawIndirect:
        return "indirect draw";
    case CheckpointKind::Dispatch:
        return "dispatch";
    case CheckpointKind::DispatchIndirect:
        return "indirect dispatch";
    case CheckpointKind::Present:
        return "present";
    case CheckpointKind::Frame:
        return "frame";
    }
    return "?";
}

std::string_view CheckpointThreadName(u64 marker) {
    switch (static_cast<CheckpointThread>((marker >> 48) & 0xFF)) {
    case CheckpointThread::Other:
        return "other";
    case CheckpointThread::GpuCommand:
        return "gpu command";
    case CheckpointThread::DrawRecorder:
        return "draw recorder";
    case CheckpointThread::Present:
        return "present";
    case CheckpointThread::Vblank:
        return "vblank";
    }
    return "?";
}

std::string DescribeCheckpoint(u64 marker) {
    const u64 number = marker & CheckpointNumberMask;
    const auto& noted = noted_checkpoints[number % NumNotedCheckpoints];
    std::string text = fmt::format("#{} {} on {}", number, CheckpointKindName(marker),
                                   CheckpointThreadName(marker));
    if (noted.marker.load(std::memory_order_relaxed) == marker) {
        const u64 detail = noted.detail.load();
        text += fmt::format(", command buffer {}, {:#x}", noted.session.load(),
                            detail & 0xffffffff);
        if (detail >> 32) {
            text += fmt::format(" ps {:#x}", detail >> 32);
        }
        if (const u64 extra = noted.extra.load()) {
            text += fmt::format(", {} vertices x {} instances", extra >> 32, extra & 0xffffffff);
        }
    }
    return text;
}

} // Anonymous namespace

namespace {
std::function<std::string(u64)> fault_address_describer;
} // Anonymous namespace

void SetFaultAddressDescriber(std::function<std::string(u64)> describer) {
    fault_address_describer = std::move(describer);
}

void SetCheckpointThread(CheckpointThread thread) {
    checkpoint_thread = thread;
}

u64 NoteCheckpoint(CheckpointKind kind, u64 session, u64 detail, u64 extra) {
    const u64 number = next_checkpoint.fetch_add(1, std::memory_order_relaxed) &
                       CheckpointNumberMask;
    const u64 marker = (u64{static_cast<u8>(kind)} << 56) |
                       (u64{static_cast<u8>(checkpoint_thread)} << 48) | number;
    auto& noted = noted_checkpoints[number % NumNotedCheckpoints];
    noted.session.store(session, std::memory_order_relaxed);
    noted.detail.store(detail, std::memory_order_relaxed);
    noted.extra.store(extra, std::memory_order_relaxed);
    noted.marker.store(marker, std::memory_order_release);
    return marker;
}

void ReportDeviceLost() {
    static std::atomic_flag reported;
    if (!current_instance || reported.test_and_set()) {
        return;
    }
    const auto& instance = *current_instance;
    LOG_CRITICAL(Render_Vulkan, "Device lost. Last checkpoint made: #{}",
                 (next_checkpoint.load() - 1) & CheckpointNumberMask);
    if (instance.gpu_checkpoints) {
        const auto report_queue = [&](vk::Queue queue, std::string_view name) {
            const auto checkpoints = queue.getCheckpointDataNV();
            if (checkpoints.empty()) {
                LOG_CRITICAL(Render_Vulkan, "Device lost: {} queue reports no checkpoint", name);
            }
            u64 last{};
            for (const auto& checkpoint : checkpoints) {
                const u64 marker = reinterpret_cast<u64>(checkpoint.pCheckpointMarker);
                last = std::max(last, marker & CheckpointNumberMask);
                LOG_CRITICAL(Render_Vulkan, "Device lost: {} queue reached {} at {}", name,
                             DescribeCheckpoint(marker), vk::to_string(checkpoint.stage));
            }
            // What was recorded right after, which the GPU never got to or hung in.
            for (u64 number = last + 1; number <= last + 24; ++number) {
                const auto& noted = noted_checkpoints[number % NumNotedCheckpoints];
                const u64 marker = noted.marker.load();
                if ((marker & CheckpointNumberMask) != number) {
                    continue;
                }
                LOG_CRITICAL(Render_Vulkan, "Device lost: then {}", DescribeCheckpoint(marker));
            }
        };
        report_queue(instance.graphics_queue, "graphics");
        if (instance.present_queue != instance.graphics_queue) {
            report_queue(instance.present_queue, "present");
        }
    }
    if (instance.device_fault) {
        const VkDevice device = *instance.device;
        VkDeviceFaultCountsEXT counts{.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceFaultInfoEXT(device, &counts, nullptr) ==
            VK_SUCCESS) {
            std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
            VkDeviceFaultInfoEXT info{
                .sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT,
                .pAddressInfos = addresses.data(),
                .pVendorInfos = vendor.data(),
            };
            counts.vendorBinarySize = 0;
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceFaultInfoEXT(device, &counts, &info);
            LOG_CRITICAL(Render_Vulkan, "Device fault: {}", info.description);
            for (u32 i = 0; i < counts.addressInfoCount; ++i) {
                LOG_CRITICAL(Render_Vulkan, "Device fault: address {:#x} (+-{:#x}), {}: {}",
                             addresses[i].reportedAddress, addresses[i].addressPrecision,
                             vk::to_string(static_cast<vk::DeviceFaultAddressTypeEXT>(
                                 addresses[i].addressType)),
                             (fault_address_describer
                                  ? fault_address_describer(addresses[i].reportedAddress)
                                  : std::string{"?"}) +
                                 (instance.address_binding_report
                                      ? DescribeBoundAddress(addresses[i].reportedAddress)
                                      : std::string{}));
            }
            for (u32 i = 0; i < counts.vendorInfoCount; ++i) {
                LOG_CRITICAL(Render_Vulkan, "Device fault: {} (code {:#x}, data {:#x})",
                             vendor[i].description, vendor[i].vendorFaultCode,
                             vendor[i].vendorFaultData);
            }
        } else {
            LOG_CRITICAL(Render_Vulkan, "Device fault: no information");
        }
    }
}

namespace {

std::vector<vk::PhysicalDevice> EnumeratePhysicalDevices(vk::UniqueInstance& instance) {
    auto [devices_result, devices] = instance->enumeratePhysicalDevices();
    ASSERT_MSG(devices_result == vk::Result::eSuccess, "Failed to enumerate physical devices: {}",
               vk::to_string(devices_result));
    return std::move(devices);
}

std::vector<std::string> GetSupportedExtensions(vk::PhysicalDevice physical) {
    const auto [extensions_result, extensions] = physical.enumerateDeviceExtensionProperties();
    if (extensions_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not query supported extensions: {}",
                  vk::to_string(extensions_result));
        return {};
    }
    std::vector<std::string> supported_extensions;
    supported_extensions.reserve(extensions.size());
    for (const auto& extension : extensions) {
        supported_extensions.emplace_back(extension.extensionName.data());
    }
    return supported_extensions;
}

vk::FormatProperties3 GetFormatProperties(vk::PhysicalDevice physical, vk::Format format) {
    vk::FormatProperties3 properties3{};
    vk::FormatProperties2 properties2 = {
        .pNext = &properties3,
    };
    physical.getFormatProperties2(format, &properties2);
    return properties3;
}

std::unordered_map<vk::Format, vk::FormatProperties3> GetFormatProperties(
    vk::PhysicalDevice physical) {
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    for (const auto& format_info : LiverpoolToVK::SurfaceFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    for (const auto& format_info : LiverpoolToVK::DepthFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    // Other miscellaneous formats, e.g. for color buffers, swizzles, or compatibility
    static constexpr std::array misc_formats = {
        vk::Format::eA2R10G10B10UnormPack32,
        vk::Format::eB8G8R8A8Unorm,
        vk::Format::eB8G8R8A8Srgb,
        vk::Format::eD24UnormS8Uint,
    };
    for (const auto& format : misc_formats) {
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    return format_properties;
}

std::string GetReadableVersion(u32 version) {
    return fmt::format("{}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
                       VK_VERSION_PATCH(version));
}

} // Anonymous namespace

Instance::Instance(bool enable_validation, bool enable_crash_diagnostic)
    : instance{CreateInstance(Frontend::WindowSystemType::Headless, enable_validation,
                              enable_crash_diagnostic)},
      physical_devices{EnumeratePhysicalDevices(instance)} {}

Instance::Instance(Frontend::WindowSDL& window, s32 physical_device_index,
                   bool enable_validation /*= false*/, bool enable_crash_diagnostic /*= false*/)
    : instance{CreateInstance(window.GetWindowInfo().type, enable_validation,
                              enable_crash_diagnostic)},
      physical_devices{EnumeratePhysicalDevices(instance)} {
    if (enable_validation) {
        debug_callback = CreateDebugCallback(*instance);
    }
    // Address binding reports (enabled with the device if supported) come through a messenger
    // of their own; the instance always has debug utils.
    if (auto [result, messenger] = instance->createDebugUtilsMessengerEXTUnique(
            vk::DebugUtilsMessengerCreateInfoEXT{
                .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
                                   vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose,
                .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eDeviceAddressBinding,
                .pfnUserCallback = AddressBindingCallback,
            });
        result == vk::Result::eSuccess) {
        address_binding_callback = std::move(messenger);
    }
    const std::size_t num_physical_devices = static_cast<u16>(physical_devices.size());
    ASSERT_MSG(num_physical_devices > 0, "No physical devices found");
    LOG_INFO(Render_Vulkan, "Found {} physical devices", num_physical_devices);

    if (physical_device_index < 0) {
        std::vector<
            std::tuple<size_t, vk::PhysicalDeviceProperties2, vk::PhysicalDeviceMemoryProperties>>
            properties2{};
        for (auto const& physical : physical_devices) {
            properties2.emplace_back(properties2.size(), physical.getProperties2(),
                                     physical.getMemoryProperties());
        }
        std::sort(properties2.begin(), properties2.end(), [](const auto& left, const auto& right) {
            const vk::PhysicalDeviceProperties& left_prop = std::get<1>(left).properties;
            const vk::PhysicalDeviceProperties& right_prop = std::get<1>(right).properties;
            const bool left_supports_api = left_prop.apiVersion >= TargetVulkanApiVersion;
            const bool right_supports_api = right_prop.apiVersion >= TargetVulkanApiVersion;
            if (left_supports_api != right_supports_api) {
                return left_supports_api;
            }

            const bool left_is_discrete =
                left_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            const bool right_is_discrete =
                right_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            if (left_is_discrete != right_is_discrete) {
                return left_is_discrete;
            }

            // Software renderers advertise system memory as device local, so they
            // would win the memory comparison below against real hardware.
            const bool left_is_cpu = left_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            const bool right_is_cpu = right_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            if (left_is_cpu != right_is_cpu) {
                return right_is_cpu;
            }

            constexpr auto get_mem = [](const vk::PhysicalDeviceMemoryProperties& mem) -> size_t {
                size_t max = 0;
                for (u32 i = 0; i < mem.memoryHeapCount; i++) {
                    const vk::MemoryHeap& heap = mem.memoryHeaps[i];
                    if (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal && heap.size > max) {
                        max = heap.size;
                    }
                }
                return max;
            };
            size_t left_mem_size = get_mem(std::get<2>(left));
            size_t right_mem_size = get_mem(std::get<2>(right));
            return left_mem_size > right_mem_size;
        });
        physical_device = physical_devices[std::get<0>(properties2[0])];
    } else {
        ASSERT_MSG(physical_device_index < num_physical_devices,
                   "Invalid physical device index {} provided when only {} devices exist",
                   physical_device_index, num_physical_devices);

        physical_device = physical_devices[physical_device_index];
    }

    available_extensions = GetSupportedExtensions(physical_device);
    format_properties = GetFormatProperties(physical_device);
    properties = physical_device.getProperties();
    memory_properties = physical_device.getMemoryProperties();
    CollectDeviceParameters();
    ASSERT_MSG(properties.apiVersion >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but only {}.{} is supported by device!",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion));

    CreateDevice();
    CollectPhysicalMemoryInfo();
    CollectImageFormatInfo();
    CollectToolingInfo();
}

Instance::~Instance() {
    if (device && Dlss::g_ready.load(std::memory_order_relaxed)) {
        // Streamline goes before the device, with the GPU done with its work.
        (void)device->waitIdle();
        Dlss::Shutdown();
    }
    ImGui::Core::Shutdown(GetDevice());
    Render::DeferredFree::Instance().Flush();
    vmaDestroyAllocator(allocator);
}

std::string Instance::GetDriverVersionName() {
    // Extracted from
    // https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/5dddea46ea1120b0df14eef8f15ff8e318e35462/functions.php#L308-L314
    const u32 version = properties.driverVersion;
    if (driver_id == vk::DriverId::eNvidiaProprietary) {
        const u32 major = (version >> 22) & 0x3ff;
        const u32 minor = (version >> 14) & 0x0ff;
        const u32 secondary = (version >> 6) & 0x0ff;
        const u32 tertiary = version & 0x003f;
        return fmt::format("{}.{}.{}.{}", major, minor, secondary, tertiary);
    }
    if (driver_id == vk::DriverId::eIntelProprietaryWindows) {
        const u32 major = version >> 14;
        const u32 minor = version & 0x3fff;
        return fmt::format("{}.{}", major, minor);
    }
    return GetReadableVersion(version);
}

bool Instance::CreateDevice() {
    const vk::StructureChain feature_chain = physical_device.getFeatures2<
        vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
        vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features,
        vk::PhysicalDeviceRobustness2FeaturesEXT,
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT,
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT,
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT,
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT, vk::PhysicalDeviceShaderClockFeaturesKHR,
        vk::PhysicalDeviceMultiDrawFeaturesEXT>();
    features = feature_chain.get().features;

    const vk::StructureChain properties_chain = physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceVulkan11Properties,
        vk::PhysicalDeviceVulkan12Properties, vk::PhysicalDeviceVulkan13Properties,
        vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    vk11_props = properties_chain.get<vk::PhysicalDeviceVulkan11Properties>();
    vk12_props = properties_chain.get<vk::PhysicalDeviceVulkan12Properties>();
    vk13_props = properties_chain.get<vk::PhysicalDeviceVulkan13Properties>();
    push_descriptor_props = properties_chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    LOG_INFO(Render_Vulkan, "Physical device subgroup size {}", vk11_props.subgroupSize);

    if (available_extensions.empty()) {
        LOG_CRITICAL(Render_Vulkan, "No extensions supported by device.");
        return false;
    }

    boost::container::static_vector<const char*, 64> enabled_extensions;
    const auto add_extension = [&](std::string_view extension) -> bool {
        const auto result =
            std::find_if(available_extensions.begin(), available_extensions.end(),
                         [&](const std::string& name) { return name == extension; });

        if (result != available_extensions.end()) {
            LOG_INFO(Render_Vulkan, "Enabling extension: {}", extension);
            enabled_extensions.push_back(extension.data());
            return true;
        }

        LOG_WARNING(Render_Vulkan, "Extension {} unavailable.", extension);
        return false;
    };

    // Required
    ASSERT_MSG(add_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}",
               VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);

    const auto robustness2_features = feature_chain.get<vk::PhysicalDeviceRobustness2FeaturesEXT>();
    ASSERT_MSG(robustness2_features.robustBufferAccess2,
               "Required Vulkan feature unavailable: robustBufferAccess2");
    ASSERT_MSG(robustness2_features.robustImageAccess2,
               "Required Vulkan feature unavailable: robustImageAccess2");
    ASSERT_MSG(robustness2_features.nullDescriptor,
               "Required Vulkan feature unavailable: nullDescriptor");

    // Optional
    maintenance_5 = add_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    maintenance_8 = add_extension(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
    attachment_feedback_loop = add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
    if (attachment_feedback_loop) {
        // INFAMOUS_FEEDBACK_STATIC=1 leaves the dynamic state extension out, to test on a GPU
        // that has it the path GPUs without it take.
        const char* force_static = std::getenv("INFAMOUS_FEEDBACK_STATIC");
        feedback_loop_dynamic =
            !(force_static && force_static[0] == '1') &&
            add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
        // Without it (AMD's Windows driver, 11-21 ROG Ally log), the layout alone used to be
        // dropped too: targets the game samples while drawing to them then switched between
        // ColorAttachment and ShaderReadOnly ~110 times a frame, which can make an AMD GPU
        // decompress them each time. Kept now, with every graphics pipeline built for feedback
        // loops instead of enabling them per draw. INFAMOUS_FEEDBACK_LAYOUT_ALONE=0 drops it.
        const char* alone = std::getenv("INFAMOUS_FEEDBACK_LAYOUT_ALONE");
        if (!feedback_loop_dynamic && alone && alone[0] == '0') {
            attachment_feedback_loop = false;
            enabled_extensions.pop_back();
        }
        LOG_INFO(Render_Vulkan, "Attachment feedback loop layout: {}",
                 !attachment_feedback_loop ? "off"
                 : feedback_loop_dynamic   ? "on, enabled per draw"
                                           : "on, in every graphics pipeline");
    }
    depth_range_unrestricted = add_extension(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
    dynamic_state_3 = add_extension(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    if (dynamic_state_3) {
        dynamic_state_3_features =
            feature_chain.get<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- extendedDynamicState3ColorWriteMask: {}",
                 dynamic_state_3_features.extendedDynamicState3ColorWriteMask);
    }
    custom_border_color = add_extension(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    depth_clip_control = add_extension(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    depth_clip_enable = add_extension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    vertex_input_dynamic_state = add_extension(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    // Games excessively leave restart enabled with lists when it isn't actually needed, and it
    // slows down KosmicKrisp due to unrolling. Revisit if KosmicKrisp moves this to mesh shaders.
    list_restart = driver_id != vk::DriverId::eMesaKosmickrisp &&
                   add_extension(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
    if (list_restart) {
        list_restart_features =
            feature_chain.get<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- primitiveTopologyListRestart: {}",
                 list_restart_features.primitiveTopologyListRestart);
        LOG_INFO(Render_Vulkan, "- primitiveTopologyPatchListRestart: {}",
                 list_restart_features.primitiveTopologyPatchListRestart);
    }
    amd_shader_explicit_vertex_parameter =
        add_extension(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME);
    if (!amd_shader_explicit_vertex_parameter) {
        fragment_shader_barycentric =
            add_extension(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    }
    provoking_vertex = add_extension(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    shader_stencil_export = add_extension(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    image_load_store_lod = add_extension(VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME);
    amd_gcn_shader = add_extension(VK_AMD_GCN_SHADER_EXTENSION_NAME);
    amd_shader_trinary_minmax = add_extension(VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME);
    nv_framebuffer_mixed_samples = add_extension(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    amd_mixed_attachment_samples = add_extension(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
    shader_atomic_float = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME);
    shader_atomic_float2 = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME);
    if (shader_atomic_float2) {
        shader_atomic_float2_features =
            feature_chain.get<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- shaderBufferFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax);
        LOG_INFO(Render_Vulkan, "- shaderImageFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderImageFloat32AtomicMinMax);
    }
    workgroup_memory_explicit_layout =
        add_extension(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
    if (workgroup_memory_explicit_layout) {
        workgroup_memory_explicit_layout_features =
            feature_chain.get<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayout: {}",
                 workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout);
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayoutScalarBlockLayout: {}",
                 workgroup_memory_explicit_layout_features
                     .workgroupMemoryExplicitLayoutScalarBlockLayout);
        LOG_INFO(
            Render_Vulkan, "- workgroupMemoryExplicitLayout16BitAccess: {}",
            workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess);
    }
    image_2d_view_of_3d = add_extension(VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME);
    if (image_2d_view_of_3d) {
        image_2d_view_of_3d_features =
            feature_chain.get<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- image2DViewOf3D: {}",
                 image_2d_view_of_3d_features.image2DViewOf3D);
        LOG_INFO(Render_Vulkan, "- sampler2DViewOf3D: {}",
                 image_2d_view_of_3d_features.sampler2DViewOf3D);
    }
    image_view_min_lod = add_extension(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
    supports_memory_budget = add_extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    // The game's memory used by the GPU in place (vk_host_import.h).
    external_memory_host = add_extension(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    // Runs of draws differing only in their index range are made with one call
    // (CommandRecorder). INFAMOUS_MULTI_DRAW=0 (settings.ini multi_draw = false) leaves it off.
    const char* multi_draw_env = std::getenv("INFAMOUS_MULTI_DRAW");
    const bool multi_draw =
        !(multi_draw_env && multi_draw_env[0] == '0') &&
        feature_chain.get<vk::PhysicalDeviceMultiDrawFeaturesEXT>().multiDraw &&
        add_extension(VK_EXT_MULTI_DRAW_EXTENSION_NAME);
    if (multi_draw) {
        const auto multi_draw_props =
            physical_device
                .getProperties2<vk::PhysicalDeviceProperties2,
                                vk::PhysicalDeviceMultiDrawPropertiesEXT>()
                .get<vk::PhysicalDeviceMultiDrawPropertiesEXT>();
        multi_draw_max = std::min<u32>(multi_draw_props.maxMultiDrawCount, 256);
        LOG_INFO(Render_Vulkan, "- maxMultiDrawCount: {}", multi_draw_props.maxMultiDrawCount);
    }
    shader_clock = add_extension(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
    if (shader_clock) {
        shader_clock_features = feature_chain.get<vk::PhysicalDeviceShaderClockFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- shaderSubgroupClock: {}",
                 shader_clock_features.shaderSubgroupClock);
    }
    // Markers in command buffers, read back after a device lost to tell where the GPU hung. They
    // cost a little on every draw, so only when asked for.
    if (const char* gpu_diag = std::getenv("INFAMOUS_GPU_DIAG"); gpu_diag && gpu_diag[0] == '1') {
        gpu_checkpoints = add_extension(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
    }
    // What the GPU faulted on. Free until it is asked, once the device is lost.
    if (std::ranges::find(available_extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME) !=
        available_extensions.end()) {
        const auto fault_chain =
            physical_device
                .getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceFaultFeaturesEXT>();
        device_fault = fault_chain.get<vk::PhysicalDeviceFaultFeaturesEXT>().deviceFault &&
                       add_extension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    }
    // Which object a faulting GPU address belonged to, alive or freed. Only reported events,
    // a few hundred a second while textures come and go.
    if (std::ranges::find(available_extensions, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME) !=
        available_extensions.end()) {
        const auto report_chain =
            physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                         vk::PhysicalDeviceAddressBindingReportFeaturesEXT>();
        address_binding_report =
            report_chain.get<vk::PhysicalDeviceAddressBindingReportFeaturesEXT>()
                .reportAddressBinding &&
            add_extension(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
    }
    const bool calibrated_timestamps =
        TRACY_GPU_ENABLED ? add_extension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) : false;

    // DLSS: the device extensions Streamline asked for, when DLSS runs on this GPU. Each must be
    // supported; VK_EXT_buffer_device_address must not be named next to the core feature.
    bool dlss_device = Dlss::DeviceSupported(physical_device);
    const size_t dlss_extensions_from = enabled_extensions.size();
    if (dlss_device) {
        for (const char* ext : Dlss::DeviceExtensions()) {
            LOG_INFO(Render_Vulkan, "DLSS: device extension {} asked for", ext);
            const bool enabled = std::ranges::any_of(
                enabled_extensions, [ext](const char* e) { return std::strcmp(e, ext) == 0; });
            if (enabled || std::strcmp(ext, "VK_EXT_buffer_device_address") == 0) {
                continue;
            }
            if (enabled_extensions.size() == enabled_extensions.capacity() || !add_extension(ext)) {
                LOG_WARNING(Render_Vulkan, "DLSS: device extension {} unavailable, DLSS off", ext);
                dlss_device = false;
            }
        }
    }

    // AMD FSR 4 (vk_fsr3.h): its ML upscaler runs on cooperative matrices, and on FP8 ones where
    // the GPU has them (RX 9000), as AMD's own sample device enables. Only with FSR's DLLs loaded;
    // without these AMD's loader runs FSR 3.1 instead. After DLSS's, so its fallback below drops
    // them too.
    bool fsr4_cooperative_matrix = false;
    bool fsr4_float8 = false;
    const auto room_for_extension = [&] {
        return enabled_extensions.size() < enabled_extensions.capacity();
    };
    if (dlss_device && Fsr3::Loaded() &&
        std::ranges::find(available_extensions, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) !=
            available_extensions.end() &&
        room_for_extension()) {
        const auto chain =
            physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                         vk::PhysicalDeviceCooperativeMatrixFeaturesKHR>();
        fsr4_cooperative_matrix =
            chain.get<vk::PhysicalDeviceCooperativeMatrixFeaturesKHR>().cooperativeMatrix &&
            add_extension(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    }
    if (fsr4_cooperative_matrix &&
        std::ranges::find(available_extensions, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME) !=
            available_extensions.end() &&
        room_for_extension()) {
        const auto chain = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                        vk::PhysicalDeviceShaderFloat8FeaturesEXT>();
        const auto& float8 = chain.get<vk::PhysicalDeviceShaderFloat8FeaturesEXT>();
        fsr4_float8 = float8.shaderFloat8 && float8.shaderFloat8CooperativeMatrix &&
                      add_extension(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    }
    if (dlss_device && Fsr3::Loaded()) {
        LOG_INFO(Render_Vulkan, "FSR: cooperative matrices {}, FP8 {} (FSR 4 needs the first)",
                 fsr4_cooperative_matrix ? "on" : "not on this GPU",
                 fsr4_float8 ? "on" : "not on this GPU");
    }

    const auto family_properties = physical_device.getQueueFamilyProperties();
    if (family_properties.empty()) {
        LOG_CRITICAL(Render_Vulkan, "Physical device reported no queues.");
        return false;
    }

    bool graphics_queue_found = false;
    for (std::size_t i = 0; i < family_properties.size(); i++) {
        const u32 index = static_cast<u32>(i);
        if (family_properties[i].queueFlags & vk::QueueFlagBits::eGraphics) {
            queue_family_index = index;
            graphics_queue_found = true;
        }
    }

    if (!graphics_queue_found) {
        LOG_CRITICAL(Render_Vulkan, "Unable to find graphics and/or present queues.");
        return false;
    }

    // A second queue of the family, when there is one, is for presenting: a present that blocks
    // in the driver (as it does every few seconds on laptops whose display hangs off the iGPU)
    // then holds up only presenting, not the game's GPU work. A third is created but unused (it
    // copied memory back to the game until 11-02), kept so DLSS's queues stay where tested.

    static constexpr std::array queue_priorities = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
                                                    1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    const u32 family_queues = family_properties[queue_family_index].queueCount;
    const u32 num_queues = std::min<u32>(family_queues, 3);
    // DLSS frame generation and Reflex: Streamline's own graphics and compute queues, after ours,
    // and an optical flow queue in a family of its own.
    const Dlss::ExtraQueues dlss_queues = dlss_device ? Dlss::RequiredQueues() : Dlss::ExtraQueues{};
    const u32 dlss_extra = dlss_queues.graphics + dlss_queues.compute;
    const bool dlss_queues_fit = num_queues + dlss_extra <= family_queues &&
                                 num_queues + dlss_extra <= queue_priorities.size();
    if (dlss_extra != 0 && !dlss_queues_fit) {
        LOG_WARNING(Render_Vulkan, "DLSS: {} more queues don't fit the family's {}", dlss_extra,
                    family_queues);
    }
    // FSR 3 frame generation's three, after Streamline's: both load at start, as PC settings
    // switches between them while playing. Without room FSR 3 still upscales.
    const u32 sl_extra = dlss_queues_fit ? dlss_extra : 0;
    const u32 fsr3_extra = dlss_device ? Fsr3::RequiredQueues().graphics : 0;
    const bool fsr3_queues_fit = fsr3_extra != 0 &&
                                 num_queues + sl_extra + fsr3_extra <= family_queues &&
                                 num_queues + sl_extra + fsr3_extra <= queue_priorities.size();
    std::array<vk::DeviceQueueCreateInfo, 2> queue_infos{};
    queue_infos[0] = vk::DeviceQueueCreateInfo{
        .queueFamilyIndex = queue_family_index,
        .queueCount = num_queues + sl_extra + (fsr3_queues_fit ? fsr3_extra : 0),
        .pQueuePriorities = queue_priorities.data(),
    };
    u32 queue_info_count = 1;
    Dlss::QueuePlacement dlss_placement{
        .family = queue_family_index,
        .own_index = 0,
        .extra_first = num_queues,
        .fsr3_first = fsr3_queues_fit ? num_queues + sl_extra : 0,
    };
    LOG_INFO(Render_Vulkan, "Queues of the family's {}: {} ours, {} Streamline's, {} FSR 3's",
             family_queues, num_queues, sl_extra, fsr3_queues_fit ? fsr3_extra : 0);
    vk::PhysicalDeviceOpticalFlowFeaturesNV optical_flow_features{.opticalFlow = true};
    const bool optical_flow_extension = std::ranges::any_of(enabled_extensions, [](const char* e) {
        return std::strcmp(e, VK_NV_OPTICAL_FLOW_EXTENSION_NAME) == 0;
    });
    if (dlss_queues.optical_flow != 0 && !optical_flow_extension) {
        LOG_WARNING(Render_Vulkan, "DLSS: optical flow queue asked for without {}",
                    VK_NV_OPTICAL_FLOW_EXTENSION_NAME);
    }
    if (dlss_queues.optical_flow != 0 && optical_flow_extension) {
        for (u32 i = 0; i < family_properties.size(); ++i) {
            if (family_properties[i].queueFlags & vk::QueueFlagBits::eOpticalFlowNV) {
                queue_infos[1] = vk::DeviceQueueCreateInfo{
                    .queueFamilyIndex = i,
                    .queueCount = 1,
                    .pQueuePriorities = queue_priorities.data(),
                };
                queue_info_count = 2;
                dlss_placement.optical_flow_family = i;
                dlss_placement.optical_flow_index = 0;
                dlss_placement.optical_flow = true;
                break;
            }
        }
        if (!dlss_placement.optical_flow) {
            LOG_WARNING(Render_Vulkan, "DLSS: no optical flow queue family on this GPU");
        }
    }

    vk11_features = feature_chain.get<vk::PhysicalDeviceVulkan11Features>();
    vk12_features = feature_chain.get<vk::PhysicalDeviceVulkan12Features>();
    vk13_features = feature_chain.get<vk::PhysicalDeviceVulkan13Features>();
    vk::StructureChain device_chain = {
        vk::DeviceCreateInfo{
            .queueCreateInfoCount = queue_info_count,
            .pQueueCreateInfos = queue_infos.data(),
            .enabledExtensionCount = static_cast<u32>(enabled_extensions.size()),
            .ppEnabledExtensionNames = enabled_extensions.data(),
        },
        vk::PhysicalDeviceFeatures2{
            .features{
                .robustBufferAccess = features.robustBufferAccess && !DiagNoRobustBuffers(),
                .imageCubeArray = features.imageCubeArray,
                .independentBlend = features.independentBlend,
                .geometryShader = features.geometryShader,
                .tessellationShader = features.tessellationShader,
                .sampleRateShading = features.sampleRateShading,
                .dualSrcBlend = features.dualSrcBlend,
                .logicOp = features.logicOp,
                .multiDrawIndirect = features.multiDrawIndirect,
                .depthClamp = features.depthClamp,
                .depthBiasClamp = features.depthBiasClamp,
                .fillModeNonSolid = features.fillModeNonSolid,
                .depthBounds = features.depthBounds,
                .wideLines = features.wideLines,
                .multiViewport = features.multiViewport,
                .samplerAnisotropy = features.samplerAnisotropy,
                .vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics,
                .fragmentStoresAndAtomics = features.fragmentStoresAndAtomics,
                .shaderImageGatherExtended = features.shaderImageGatherExtended,
                .shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats,
                .shaderStorageImageMultisample = features.shaderStorageImageMultisample,
                .shaderClipDistance = features.shaderClipDistance,
                .shaderFloat64 = features.shaderFloat64,
                .shaderInt64 = features.shaderInt64,
                .shaderInt16 = features.shaderInt16,
                .shaderResourceMinLod = features.shaderResourceMinLod,
                .sparseBinding = features.sparseBinding,
                .sparseResidencyBuffer = features.sparseResidencyBuffer,
            },
        },
        vk::PhysicalDeviceVulkan11Features{
            .storageBuffer16BitAccess = vk11_features.storageBuffer16BitAccess,
            .shaderDrawParameters = vk11_features.shaderDrawParameters,
        },
        vk::PhysicalDeviceVulkan12Features{
            .samplerMirrorClampToEdge = vk12_features.samplerMirrorClampToEdge,
            .drawIndirectCount = vk12_features.drawIndirectCount,
            .storageBuffer8BitAccess = vk12_features.storageBuffer8BitAccess,
            .shaderBufferInt64Atomics = vk12_features.shaderBufferInt64Atomics,
            .shaderSharedInt64Atomics = vk12_features.shaderSharedInt64Atomics,
            .shaderFloat16 = vk12_features.shaderFloat16,
            .shaderInt8 = vk12_features.shaderInt8,
            .scalarBlockLayout = vk12_features.scalarBlockLayout,
            .uniformBufferStandardLayout = vk12_features.uniformBufferStandardLayout,
            .separateDepthStencilLayouts = vk12_features.separateDepthStencilLayouts,
            .hostQueryReset = vk12_features.hostQueryReset,
            .timelineSemaphore = vk12_features.timelineSemaphore,
            .bufferDeviceAddress = vk12_features.bufferDeviceAddress,
            .shaderOutputLayer = vk12_features.shaderOutputLayer,
        },
        vk::PhysicalDeviceVulkan13Features{
            .robustImageAccess = vk13_features.robustImageAccess,
            .pipelineCreationCacheControl = vk13_features.pipelineCreationCacheControl,
            .shaderDemoteToHelperInvocation = vk13_features.shaderDemoteToHelperInvocation,
            .subgroupSizeControl = vk13_features.subgroupSizeControl,
            .synchronization2 = vk13_features.synchronization2,
            .dynamicRendering = vk13_features.dynamicRendering,
            .maintenance4 = vk13_features.maintenance4,
        },
        // Extensions
        vk::PhysicalDeviceCustomBorderColorFeaturesEXT{
            .customBorderColors = true,
            .customBorderColorWithoutFormat = true,
        },
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT{
            .extendedDynamicState3ColorWriteMask =
                dynamic_state_3_features.extendedDynamicState3ColorWriteMask,
        },
        vk::PhysicalDeviceDepthClipControlFeaturesEXT{
            .depthClipControl = true,
        },
        vk::PhysicalDeviceDepthClipEnableFeaturesEXT{
            .depthClipEnable = true,
        },
        vk::PhysicalDeviceRobustness2FeaturesEXT{
            .robustBufferAccess2 = !DiagNoRobustBuffers(),
            .robustImageAccess2 = true,
            .nullDescriptor = true,
        },
        vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT{
            .vertexInputDynamicState = true,
        },
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT{
            .primitiveTopologyListRestart = list_restart_features.primitiveTopologyListRestart,
            .primitiveTopologyPatchListRestart =
                list_restart_features.primitiveTopologyPatchListRestart,
        },
        vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR{
            .fragmentShaderBarycentric = true,
        },
        vk::PhysicalDeviceProvokingVertexFeaturesEXT{
            .provokingVertexLast = true,
        },
        vk::PhysicalDeviceVertexAttributeDivisorFeatures{
            .vertexAttributeInstanceRateDivisor = true,
        },
        vk::PhysicalDeviceMaintenance5FeaturesKHR{
            .maintenance5 = true,
        },
        vk::PhysicalDeviceMaintenance8FeaturesKHR{
            .maintenance8 = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT{
            .attachmentFeedbackLoopLayout = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT{
            .attachmentFeedbackLoopDynamicState = true,
        },
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT{
            .shaderBufferFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax,
            .shaderImageFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderImageFloat32AtomicMinMax,
        },
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR{
            .workgroupMemoryExplicitLayout =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout,
            .workgroupMemoryExplicitLayoutScalarBlockLayout =
                workgroup_memory_explicit_layout_features
                    .workgroupMemoryExplicitLayoutScalarBlockLayout,
            .workgroupMemoryExplicitLayout16BitAccess =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess,
        },
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT{
            .image2DViewOf3D = image_2d_view_of_3d_features.image2DViewOf3D,
            .sampler2DViewOf3D = image_2d_view_of_3d_features.sampler2DViewOf3D,
        },
        vk::PhysicalDeviceImageViewMinLodFeaturesEXT{
            .minLod = true,
        },
        vk::PhysicalDeviceShaderClockFeaturesKHR{
            .shaderSubgroupClock = shader_clock_features.shaderSubgroupClock,
        },
        vk::PhysicalDeviceFaultFeaturesEXT{
            .deviceFault = true,
        },
        vk::PhysicalDeviceAddressBindingReportFeaturesEXT{
            .reportAddressBinding = true,
        },
        vk::PhysicalDeviceMultiDrawFeaturesEXT{
            .multiDraw = true,
        },
        vk::PhysicalDeviceCooperativeMatrixFeaturesKHR{
            .cooperativeMatrix = true,
        },
        vk::PhysicalDeviceShaderFloat8FeaturesEXT{
            .shaderFloat8 = true,
            .shaderFloat8CooperativeMatrix = true,
        },
    };

    if (!custom_border_color) {
        device_chain.unlink<vk::PhysicalDeviceCustomBorderColorFeaturesEXT>();
    }
    if (!dynamic_state_3) {
        device_chain.unlink<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
    }
    if (!depth_clip_control) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipControlFeaturesEXT>();
    }
    if (!depth_clip_enable) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>();
    }
    if (!vertex_input_dynamic_state) {
        device_chain.unlink<vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT>();
    }
    if (!list_restart) {
        device_chain.unlink<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
    }
    if (!fragment_shader_barycentric) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR>();
    }
    if (!provoking_vertex) {
        device_chain.unlink<vk::PhysicalDeviceProvokingVertexFeaturesEXT>();
    }
    if (!maintenance_5) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance5FeaturesKHR>();
    }
    if (!maintenance_8) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance8FeaturesKHR>();
    }
    if (!attachment_feedback_loop) {
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT>();
    }
    if (!attachment_feedback_loop || !feedback_loop_dynamic) {
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT>();
    }
    if (!shader_atomic_float2) {
        device_chain.unlink<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
    }
    if (!workgroup_memory_explicit_layout) {
        device_chain.unlink<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
    }
    if (!image_2d_view_of_3d) {
        device_chain.unlink<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
    }
    if (!image_view_min_lod) {
        device_chain.unlink<vk::PhysicalDeviceImageViewMinLodFeaturesEXT>();
    }
    if (!shader_clock) {
        device_chain.unlink<vk::PhysicalDeviceShaderClockFeaturesKHR>();
    }
    if (!multi_draw) {
        device_chain.unlink<vk::PhysicalDeviceMultiDrawFeaturesEXT>();
    }
    if (!device_fault) {
        device_chain.unlink<vk::PhysicalDeviceFaultFeaturesEXT>();
    }
    if (!address_binding_report) {
        device_chain.unlink<vk::PhysicalDeviceAddressBindingReportFeaturesEXT>();
    }
    if (!fsr4_cooperative_matrix) {
        device_chain.unlink<vk::PhysicalDeviceCooperativeMatrixFeaturesKHR>();
    }
    if (!fsr4_float8) {
        device_chain.unlink<vk::PhysicalDeviceShaderFloat8FeaturesEXT>();
    }

    // VK_NVX_binary_import (DLSS) needs free address space below 1 TB, held out of the game's
    // until now (Core::ReleaseDriverVaHole).
    Core::ReleaseDriverVaHole();
    if (dlss_placement.optical_flow) {
        // The optical flow queue needs the feature on: put at the head of the chain.
        auto& device_ci = device_chain.get<vk::DeviceCreateInfo>();
        optical_flow_features.pNext = const_cast<void*>(device_ci.pNext);
        device_ci.pNext = &optical_flow_features;
    }
    Common::Log::Flush();
    auto [device_result, dev] = physical_device.createDeviceUnique(device_chain.get());
    if (device_result != vk::Result::eSuccess && dlss_device) {
        // Some drivers refuse a device with what Streamline asked for: made again without, and
        // the game keeps its own anti-aliasing.
        LOG_WARNING(Render_Vulkan,
                    "DLSS: the driver refused the device with its extensions ({}), DLSS off",
                    vk::to_string(device_result));
        dlss_device = false;
        enabled_extensions.resize(dlss_extensions_from);
        // FSR 4's extensions came after DLSS's: gone with them, and their features.
        if (fsr4_cooperative_matrix) {
            device_chain.unlink<vk::PhysicalDeviceCooperativeMatrixFeaturesKHR>();
            fsr4_cooperative_matrix = false;
        }
        if (fsr4_float8) {
            device_chain.unlink<vk::PhysicalDeviceShaderFloat8FeaturesEXT>();
            fsr4_float8 = false;
        }
        auto& device_ci = device_chain.get<vk::DeviceCreateInfo>();
        device_ci.enabledExtensionCount = static_cast<u32>(enabled_extensions.size());
        device_ci.ppEnabledExtensionNames = enabled_extensions.data();
        // Without DLSS's queues and the optical flow feature either.
        queue_infos[0].queueCount = num_queues;
        device_ci.queueCreateInfoCount = 1;
        if (dlss_placement.optical_flow) {
            device_ci.pNext = optical_flow_features.pNext;
        }
        auto retry = physical_device.createDeviceUnique(device_chain.get());
        device_result = retry.result;
        dev = std::move(retry.value);
    }
    if (device_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render_Vulkan, "Failed to create device: {}", vk::to_string(device_result));
        return false;
    }
    device = std::move(dev);

    VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);

    graphics_queue = device->getQueue(queue_family_index, 0);
    if (dlss_device) {
        LOG_INFO(Render_Vulkan, "DLSS: device created");
        Common::Log::Flush();
        Dlss::DeviceCreated(*instance, physical_device, *device, dlss_placement);
    }
    present_queue = device->getQueue(queue_family_index, num_queues > 1 ? 1 : 0);
    LOG_INFO(Render_Vulkan, "Present queue: {}", num_queues > 1 ? "separate" : "shared");

    current_instance = this;
    if (gpu_checkpoints) {
        LOG_INFO(Render_Vulkan, "GPU checkpoints: on (INFAMOUS_GPU_DIAG)");
    }

    if (calibrated_timestamps) {
        const auto [time_domains_result, time_domains] =
            physical_device.getCalibrateableTimeDomainsEXT();
        if (time_domains_result == vk::Result::eSuccess) {
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eQueryPerformanceCounter) != time_domains.cend();
            if (has_host_time_domain) {
                static constexpr std::string_view context_name{"vk_rasterizer"};
                profiler_context = TracyVkContextHostCalibrated(
                    *instance, physical_device, *device,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr);
                TracyVkContextName(profiler_context, context_name.data(), context_name.size());
            }
        } else {
            LOG_WARNING(Render_Vulkan, "Could not query calibrated time domains for profiling: {}",
                        vk::to_string(time_domains_result));
        }
    }

    CreateAllocator();
    return true;
}

void Instance::CreateAllocator() {
    const VmaVulkanFunctions functions = {
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };

    // Every block of memory VMA takes from the driver, for TextureCache::CompactVram.
    static const VmaDeviceMemoryCallbacks memory_callbacks = {
        .pfnAllocate =
            [](VmaAllocator allocator, uint32_t memory_type, VkDeviceMemory memory,
               VkDeviceSize size, void*) {
                const VkPhysicalDeviceMemoryProperties* props{};
                vmaGetMemoryProperties(allocator, &props);
                const bool device_local = props->memoryTypes[memory_type].propertyFlags &
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
                Render::VramBlocks::OnAllocate(memory, size, device_local);
            },
        .pfnFree = [](VmaAllocator, uint32_t, VkDeviceMemory memory, VkDeviceSize,
                      void*) { Render::VramBlocks::OnFree(memory); },
        .pUserData = nullptr,
    };
    LogVramAt("device made");
    const VmaAllocatorCreateInfo allocator_info = {
        .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT,
        .physicalDevice = physical_device,
        // 32 MB blocks rather than VMA's 256 MB: a block goes back to the driver only once
        // nothing is left in it, and textures freed and made again (streaming, texture_detail
        // changes) left ~500-770 MB of free space trapped inside 256 MB blocks (11-22).
        // (After .device: designated initializers go in the struct's order.)
        .device = *device,
        .preferredLargeHeapBlockSize = 32ull << 20,
        .pDeviceMemoryCallbacks = &memory_callbacks,
        .pVulkanFunctions = &functions,
        .instance = *instance,
        .vulkanApiVersion = TargetVulkanApiVersion,
    };

    const VkResult result = vmaCreateAllocator(&allocator_info, &allocator);
    if (result != VK_SUCCESS) {
        UNREACHABLE_MSG("Failed to initialize VMA with error {}",
                        vk::to_string(vk::Result{result}));
    }
}

void Instance::CollectDeviceParameters() {
    const vk::StructureChain property_chain =
        physical_device
            .getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceDriverProperties>();
    const vk::PhysicalDeviceDriverProperties driver =
        property_chain.get<vk::PhysicalDeviceDriverProperties>();

    driver_id = driver.driverID;
    vendor_name = driver.driverName.data();

    const std::string model_name{GetModelName()};
    const std::string driver_version = GetDriverVersionName();
    const std::string driver_name = fmt::format("{} {}", vendor_name, driver_version);
    const std::string api_version = GetReadableVersion(properties.apiVersion);
    const std::string extensions = fmt::format("{}", fmt::join(available_extensions, ", "));

    LOG_INFO(Render_Vulkan, "GPU_Vendor: {}", vendor_name);
    LOG_INFO(Render_Vulkan, "GPU_Model: {}", model_name);
    LOG_INFO(Render_Vulkan, "GPU_Integrated: {}", IsIntegrated() ? "Yes" : "No");
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Driver: {}", driver_name);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Version: {}", api_version);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Extensions: {}", extensions);
}

void Instance::CollectPhysicalMemoryInfo() {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = supports_memory_budget ? &budget : nullptr,
    };
    physical_device.getMemoryProperties2(&props);
    const auto& memory_props = props.memoryProperties;
    const size_t num_props = memory_props.memoryHeapCount;
    total_memory_budget = 0;
    u64 device_initial_usage = 0;
    u64 local_memory = 0;
    for (size_t i = 0; i < num_props; ++i) {
        const bool is_device_local =
            (memory_props.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) !=
            vk::MemoryHeapFlags{};
        if (!IsIntegrated() && !is_device_local) {
            // Ignore non-device local memory on discrete GPUs.
            continue;
        }
        valid_heaps.push_back(i);
        if (is_device_local) {
            local_memory += memory_props.memoryHeaps[i].size;
        }
        if (supports_memory_budget) {
            device_initial_usage += budget.heapUsage[i];
            total_memory_budget += budget.heapBudget[i];
            continue;
        }
        // If memory budget is not supported, use the size of the heap as the budget.
        total_memory_budget += memory_props.memoryHeaps[i].size;
    }
    if (!IsIntegrated()) {
        // We reserve some memory for the system.
        const u64 system_memory = std::min<u64>(total_memory_budget / 8, 1_GB);
        total_memory_budget -= system_memory;
        return;
    }
    // Leave at least 8 GB for the system on integrated GPUs.
    const s64 available_memory = static_cast<s64>(total_memory_budget - device_initial_usage);
    total_memory_budget =
        static_cast<u64>(std::max<s64>(available_memory - 8_GB, static_cast<s64>(2_GB)));
}

void Instance::CollectImageFormatInfo() {
    // Check for block texel view support using basic image format info.
    const vk::PhysicalDeviceImageFormatInfo2 block_texel_view_info{
        .format = vk::Format::eBc1RgbaUnormBlock,
        .type = vk::ImageType::e2D,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled,
        .flags = vk::ImageCreateFlagBits::eBlockTexelViewCompatible,
    };
    const auto block_texel_view_props =
        physical_device.getImageFormatProperties2(block_texel_view_info);
    supports_block_texel_view = block_texel_view_props.result == vk::Result::eSuccess;
    LOG_INFO(Render_Vulkan, "Block Texel View support: {}",
             supports_block_texel_view ? "Yes" : "No");

    // Check and log format support details.
    for (const auto& format : LiverpoolToVK::SurfaceFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Surface format data_format={}, number_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.data_format),
                        static_cast<u32>(format.number_format), vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
    for (const auto& format : LiverpoolToVK::DepthFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Depth format z_format={}, stencil_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.z_format), static_cast<u32>(format.stencil_format),
                        vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
}

void Instance::CollectToolingInfo() const {
    if (driver_id == vk::DriverId::eAmdProprietary ||
        driver_id == vk::DriverId::eIntelProprietaryWindows) {
        // AMD: Causes issues with Reshade.
        // Intel: Causes crash on start.
        return;
    }
    const auto [tools_result, tools] = physical_device.getToolProperties();
    if (tools_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not get Vulkan tool properties: {}",
                  vk::to_string(tools_result));
        return;
    }
    for (const vk::PhysicalDeviceToolProperties& tool : tools) {
        const std::string_view name = tool.name;
        LOG_INFO(Render_Vulkan, "Attached debugging tool: {}", name);
    }
}

u64 Instance::GetDeviceMemoryUsage() const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT memory_budget_props{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = &memory_budget_props,
    };
    physical_device.getMemoryProperties2(&props);

    u64 total_usage = 0;
    for (const size_t heap : valid_heaps) {
        total_usage += memory_budget_props.heapUsage[heap];
    }
    return total_usage;
}

void Instance::LogVramAt(std::string_view step) const {
    if (supports_memory_budget) {
        LOG_INFO(Render_Vulkan, "VRAM at start, {}: {} MB", step, GetDeviceMemoryUsage() >> 20);
    }
}

u64 Instance::GetLiveMemoryBudget() const {
    if (!supports_memory_budget) {
        return total_memory_budget;
    }
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT memory_budget_props{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = &memory_budget_props,
    };
    physical_device.getMemoryProperties2(&props);

    u64 total_budget = 0;
    for (const size_t heap : valid_heaps) {
        total_budget += memory_budget_props.heapBudget[heap];
    }
    return total_budget;
}

vk::FormatFeatureFlags2 Instance::GetFormatFeatureFlags(vk::Format format) const {
    const auto it = format_properties.find(format);
    if (it == format_properties.end()) {
        UNIMPLEMENTED_MSG("Properties of format {} have not been queried.", vk::to_string(format));
    }

    return it->second.optimalTilingFeatures | it->second.bufferFeatures;
}

bool Instance::IsFormatSupported(const vk::Format format,
                                 const vk::FormatFeatureFlags2 flags) const {
    if (format == vk::Format::eUndefined) [[unlikely]] {
        return true;
    }
    return (GetFormatFeatureFlags(format) & flags) == flags;
}

vk::Format Instance::GetSupportedFormat(const vk::Format format,
                                        const vk::FormatFeatureFlags2 flags) const {
    if (!IsFormatSupported(format, flags)) [[unlikely]] {
        switch (format) {
        case vk::Format::eD16UnormS8Uint:
            if (IsFormatSupported(vk::Format::eD24UnormS8Uint, flags)) {
                return vk::Format::eD24UnormS8Uint;
            }
            if (IsFormatSupported(vk::Format::eD32SfloatS8Uint, flags)) {
                return vk::Format::eD32SfloatS8Uint;
            }
            break;
        case vk::Format::eR8Srgb:
            if (IsFormatSupported(vk::Format::eR8Unorm, flags)) {
                return vk::Format::eR8Unorm;
            }
            break;
        case vk::Format::eR8G8Srgb:
            if (IsFormatSupported(vk::Format::eR8G8Unorm, flags)) {
                return vk::Format::eR8G8Unorm;
            }
            break;
        default:
            break;
        }
    }
    return format;
}

} // namespace Render::Vk
