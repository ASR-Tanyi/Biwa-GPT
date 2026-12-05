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
#include "biwa/lift/functions.h"

namespace biwa::lift {

struct PortBinding {
    std::string callback;
    bool with_context;
};

struct PortRuntime {
    std::optional<std::uint64_t> stack_size;
    std::optional<std::uint64_t> heap_capacity;
    std::optional<std::uint64_t> system_resource_size;
    std::optional<std::uint64_t> max_blocks;
    std::optional<bool> run_main_initializers;
    std::optional<bool> apply_main_relocations;
    bool boot_rtld = false;
    std::optional<std::uint32_t> main_thread_handle;
};

struct PortRevision {
    Sha256Digest build_id{};
    Sha256Digest sha256{};
    std::vector<std::uint64_t> entries;
    std::map<std::uint64_t, PortBinding> hooks;
    std::map<std::uint64_t, PortBinding> takeovers;
    std::optional<std::uint64_t> entry;
    std::string module = "main";
    bool fallback_on_unsupported = false;
    std::map<std::string, PortBinding, std::less<>> symbol_takeovers;
    std::vector<BiwaCodePatch> patches;
    AnalysisHints analysis;
    PortRuntime runtime;  // Revision-wide configuration stored on main.
};

using PortModules = std::map<std::string, PortRevision, std::less<>>;

struct PortProfile {
    std::uint64_t title_id;
    std::map<std::string, PortModules, std::less<>> revisions;
};

bool IsPortModuleName(std::string_view name);
PortProfile ReadPortProfile(const std::filesystem::path& path);
PortRevision ReadPortRevision(const std::filesystem::path& path, std::string_view version,
                              std::string_view module = "main");

}  // namespace biwa::lift
