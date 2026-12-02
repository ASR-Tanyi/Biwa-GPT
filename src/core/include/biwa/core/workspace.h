// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/sha256.h"

namespace biwa {

// One NSO per slot in the common launcher's guest image region.
inline constexpr std::size_t kMaxWorkspaceModules = 128;

struct WorkspaceModule {
    std::string name;
    Sha256Digest build_id;
    Sha256Digest sha256;

    bool operator==(const WorkspaceModule&) const = default;
};

struct WorkspaceRomfs {
    std::uint64_t size;
    Sha256Digest sha256;

    bool operator==(const WorkspaceRomfs&) const = default;
};

struct Workspace {
    std::uint64_t title_id;
    std::string revision;
    std::vector<WorkspaceModule> modules;  // Main first, then companion import lookup order.
    std::optional<WorkspaceRomfs> romfs;
    Sha256Digest manifest_sha256;
};

bool IsWorkspaceName(std::string_view name);
Result<Workspace> ReadWorkspace(const std::filesystem::path& directory);
Status WriteWorkspace(const std::filesystem::path& directory, const Workspace& workspace);

}  // namespace biwa
