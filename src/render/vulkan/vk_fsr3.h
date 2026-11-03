// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// AMD FSR 3.1 upscaling and frame generation through AMD's signed amd_fidelityfx_vk.dll
// (FidelityFX SDK 1.1.4, MIT; externals/fidelityfx), loaded at run time from next to the exe.
// settings.ini fsr3 (INFAMOUS_UPSCALER = fsr3) puts it in Streamline's place behind vk_dlss.h:
// the same resolve hook, render size and HUD layer, any GPU. Frame generation (fsr3_fg = on,
// INFAMOUS_FSR3_FG = 1) replaces the swapchain with FFX's, which presents a generated frame
// between each two the game makes, paced on a thread of its own.

#pragma once

#include <atomic>
#include <mutex>

#include "common/types.h"
#include "render/vulkan/vk_common.h"
#include "render/vulkan/vk_dlss.h"

namespace Render::Vk::Fsr3 {

/// settings.ini fsr3 picked FSR 3 (INFAMOUS_UPSCALER = fsr3).
bool Wanted();
/// ...and its frame generation (INFAMOUS_FSR3_FG = 1).
bool FrameGenWanted();

/// Instance creation: loads the DLL. False = not there or not loadable (DLSS path stays off).
bool Startup();
/// The queues frame generation needs of the graphics family besides ours.
Dlss::ExtraQueues RequiredQueues();
/// After the device and its queues exist; true when FSR 3 can run.
bool DeviceCreated(vk::Instance instance, vk::PhysicalDevice physical_device, vk::Device device,
                   const Dlss::QueuePlacement& queues, vk::Queue present_queue);

/// One upscale into `cmdbuf` (Dlss::Evaluate's contract). Jitter in pixels.
bool Evaluate(vk::CommandBuffer cmdbuf, const Dlss::EvalImage& color, const Dlss::EvalImage& motion,
              const Dlss::EvalImage& depth, const Dlss::EvalImage& output, float jitter_x,
              float jitter_y, bool reset);
/// The resolve, after Evaluate: frame generation's prepare pass, in the command buffer of the
/// draw scheduler's `tick`.
void TagFrameGenInputs(vk::CommandBuffer cmdbuf, const Dlss::EvalImage& depth,
                       const Dlss::EvalImage& motion, float jitter_x, float jitter_y, u64 tick);
/// The present thread, right before presenting a game frame whose work ends at the draw
/// scheduler's `ready_tick` (0 = not a game frame): frame generation configured for it.
void BeforePresent(u64 ready_tick);

bool FrameGenAvailable();
/// PC settings fsr3_fg while playing: generated frames shown or not (frame generation loaded at
/// start).
inline std::atomic<bool> g_fg_user{true};
/// FFX's swapchain functions while frame generation runs; null members = the driver's.
const Dlss::SwapchainFunctions& Swapchain();
/// FFX's present while frame generation runs, else null.
PFN_vkQueuePresentKHR PresentFunction();
/// FFX couldn't make the swapchain: frame generation off for the session.
void FrameGenFailed();

/// The lock of our present queue (Scheduler::PresentQueueMutex), which FFX's swapchain also
/// submits to from threads of its own: its submits take it, unless this thread holds it already
/// (PresentQueueHeld, around the presenter's present).
void SetPresentQueueMutex(std::mutex* mutex);
struct PresentQueueHeld {
    PresentQueueHeld();
    ~PresentQueueHeld();
};
/// Instance destruction, the GPU idle.
void Shutdown();

} // namespace Render::Vk::Fsr3
