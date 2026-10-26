// SPDX-FileCopyrightText: Copyright 2019-2026 rpcs3 Project
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <utility>
#include <vector>

#include "common/types.h"
#include "core/libraries/np/np_manager.h"
#include "core/libraries/np/np_types.h"
#include "core/libraries/system/userservice.h"

namespace Libraries::Np {

/// The game plays offline: no user is ever signed in to PSN, and trophies are kept only in the
/// local trophy files (np_trophy). What NpManager and NpTrophy ask of the online side.
class NpHandler {
public:
    static NpHandler& GetInstance();

    void Initialize() {}
    void OnUserLoggedIn(s32) {}
    void OnUserLoggedOut(s32) {}

    bool IsPsnSignedIn(s32) const {
        return false;
    }
    OrbisNpId GetNpId(s32) const {
        return {};
    }
    OrbisNpOnlineId GetOnlineId(s32) const {
        return {};
    }
    OrbisNpAccountId GetAccountId(s32) const {
        return 0;
    }
    s32 GetUserIdByAccountId(u64) const {
        return -1;
    }
    s32 GetUserIdByOnlineId(const OrbisNpOnlineId&) const {
        return -1;
    }

    void ReportTrophyUnlock(s32, s32, s32, u64) {}
    void SyncTrophies(s32, s32, const std::vector<std::pair<s32, u64>>&,
                      std::function<void(const std::vector<std::pair<s32, u64>>&)>) {}

    using StateCallback = std::function<void(Libraries::UserService::OrbisUserServiceUserId user_id,
                                             NpManager::OrbisNpState state)>;
    s32 RegisterStateCallback(StateCallback, void*) {
        return 0;
    }
    void UnregisterStateCallback(s32) {}
};

} // namespace Libraries::Np
