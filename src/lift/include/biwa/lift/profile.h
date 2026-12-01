// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/sha256.h"

namespace biwa::lift {

struct PortBinding {
    std::string callback;
    bool with_context;
};

struct PortRevision {
    Sha256Digest build_id{};
    Sha256Digest sha256{};
    std::vector<std::uint64_t> entries;
    std::map<std::uint64_t, PortBinding> hooks;
    std::map<std::uint64_t, PortBinding> takeovers;
    std::optional<std::uint64_t> entry;
    std::string module = "main";
};

bool IsPortModuleName(std::string_view name);
PortRevision ReadPortRevision(const std::filesystem::path& path, std::string_view version,
                              std::string_view module = "main");

}  // namespace biwa::lift
