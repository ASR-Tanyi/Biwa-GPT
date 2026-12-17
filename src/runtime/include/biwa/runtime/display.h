// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>

namespace biwa::runtime {
// Default buffer size returned by the handheld VI producer on connect.
inline constexpr unsigned kHandheldWidth = 1280;
inline constexpr unsigned kHandheldHeight = 720;
inline constexpr auto kVsyncPeriod = std::chrono::nanoseconds(16666667);
}  // namespace biwa::runtime
