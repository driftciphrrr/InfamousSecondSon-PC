// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Render::Vk {

class Instance;

/// The game's memory used by the GPU in place (VK_EXT_external_memory_host), instead of a GPU
/// copy kept up to date by page protection. First step: find out whether the driver takes the
/// game's memory at all. The game's memory is one file mapping (AddressSpace's backing) seen
/// at each game address through MapViewOfFile3, which drivers may refuse as host memory.
///
/// ProbeHostImport tries the backing view and the regions the game rewrites every frame
/// (the hot fault region, the particle arena) once, and logs what was accepted, the memory
/// types offered and how long each import took. Nothing is kept or used.
/// Only with INFAMOUS_HOST_IMPORT_PROBE=1: it holds the draw recording thread ~0.4 s.
///
/// 11-23, RTX 5060: the backing view imports (HostAllocation, types HostVisible|HostCoherent
/// [|HostCached], 64 MB in 29 ms, 1 GB in 294 ms); the game's own addresses do not
/// (ErrorOutOfDeviceMemory, their pages are protected), nor does HostMappedForeignMemory.
void ProbeHostImport(const Instance& instance);

} // namespace Render::Vk
