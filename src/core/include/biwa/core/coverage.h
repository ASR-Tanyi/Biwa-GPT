// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace biwa {

Result<std::vector<std::uint64_t>> ReadCoverage(const std::filesystem::path& path, std::span<const std::uint8_t, 32> build_id,
                                                std::span<const std::uint8_t, 32> sha256);
Status WriteCoverage(const std::filesystem::path& path, std::span<const std::uint8_t, 32> build_id, std::span<const std::uint8_t, 32> sha256,
                     std::span<const std::uint64_t> offsets);

}  // namespace biwa
