// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/sha256.h"

namespace biwa::lift {

struct PortRevision {
    Sha256Digest build_id{};
    Sha256Digest sha256{};
    std::vector<std::uint64_t> entries;
    std::map<std::uint64_t, std::string> hooks;
    std::map<std::uint64_t, std::string> takeovers;
};

PortRevision ReadPortRevision(const std::filesystem::path& path, std::string_view version);

}  // namespace biwa::lift
