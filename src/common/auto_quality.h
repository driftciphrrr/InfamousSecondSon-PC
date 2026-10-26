// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

#include "common/types.h"

/// quality = auto learns from play: the frame profiler measures how busy the host GPU is in
/// gameplay, and the next start moves the preset a step down when the GPU held the frame rate
/// back, or a step up when it had plenty of room. Kept in auto_quality.ini in the user folder.
namespace Common::AutoQuality {

/// Levels auto steps between, lowest first.
enum Level : int { Lowest = 0, Low = 1, Medium = 2, High = 3 };

struct Record {
    std::string gpu;      ///< Name of the graphics card measured; another card starts over.
    int level = Medium;   ///< Level the measured session ran at.
    int ceiling = High;   ///< Highest level not found too slow on this card.
    int moved = 0;        ///< Step the session's start took: -1 down, 1 up, 0 none.
    u64 frames = 0;       ///< Gameplay frames measured.
    u64 bound_frames = 0; ///< Those where the host GPU was the limit.
    double load_sum = 0;  ///< Sum over them of host GPU time / frame time.
};

std::optional<Record> Load();

/// Starts measuring a session that runs at record.level on record.gpu (written at once, with
/// no frames, so a short session decides nothing).
void StartSession(const Record& record);

/// From the frame profiler: one gameplay frame, and whether the host GPU was the limit.
void AddFrame(bool gpu_bound, double gpu_load);

} // namespace Common::AutoQuality
