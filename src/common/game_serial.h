// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

namespace Common {

/// The two retail serials supported by this inFAMOUS Second Son build.
inline constexpr std::string_view InfamousSecondSonCusa00004 = "CUSA00004";
inline constexpr std::string_view InfamousSecondSonCusa00223 = "CUSA00223";

constexpr bool IsInfamousSecondSonTitle(std::string_view serial) noexcept {
    return serial == InfamousSecondSonCusa00004 || serial == InfamousSecondSonCusa00223;
}

} // namespace Common
