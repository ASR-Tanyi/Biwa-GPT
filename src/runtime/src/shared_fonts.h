// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::runtime {

inline constexpr std::uint64_t kFontSharedMemorySize = 0x1100000;
inline constexpr std::size_t kSharedFontCount = 6;

struct SharedFonts {
    struct Entry {
        std::uint32_t offset;
        std::uint32_t size;
    };
    std::array<Entry, kSharedFontCount> entries{};
    std::vector<std::byte> image;
};

const SharedFonts& DefaultSharedFonts();
Result<std::unique_ptr<const SharedFonts>> ReadSharedFontOverrides(const std::filesystem::path& directory);

}  // namespace biwa::runtime
