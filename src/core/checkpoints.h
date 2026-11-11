// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <string>
#include <vector>

/// Checkpoint library: every finished game save (autosave at a checkpoint) is copied to
/// <user dir>/Checkpoints/<title>/<time>/, so any checkpoint reached once can be put back later.
namespace Core::Checkpoints {

struct Entry {
    std::string id;    ///< folder name, YYYYMMDD-HHMMSS
    std::string label; ///< the save's subtitle, e.g. "(Autosave) Darkness (Infamous) - 74%"
    std::string when;  ///< "Nov 12 18:05"
};

/// Save mount bookkeeping (SaveInstance): restores wait until nothing is mounted.
void OnMount();
/// A save was unmounted; writable = the game wrote it, so a snapshot is taken shortly after.
void OnUnmount(const std::filesystem::path& slot_dir, bool writable);

/// Newest first.
std::vector<Entry> List();

/// Puts the checkpoint's slots back in place of the title's current slots (current state is
/// snapshotted first). Returns an empty string on success, else the reason it did not.
std::string Restore(const std::string& id);

} // namespace Core::Checkpoints
