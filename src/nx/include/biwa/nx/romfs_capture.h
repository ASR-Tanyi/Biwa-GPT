// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "biwa/core/sha256.h"
#include "biwa/nx/storage.h"

namespace biwa::nx {

inline constexpr std::uint64_t kRomfsCaptureLimit = 64 * 1024 * 1024;

struct RomfsCaptureSummary {
    std::size_t files = 0;
    std::uint64_t file_bytes = 0;
    std::uint64_t packed_bytes = 0;
};

// Writes each byte first read from the source at most once. The capture keeps the source's
// logical size and pins the play folder's compiled manifest identity. Path prefixes (with or
// without a leading slash) pre-pack matching files and metadata before recording live reads.
// Base captures are checked against the source and their ranges are omitted from the output.
Result<StoragePtr> CaptureRomfs(StoragePtr source, const std::filesystem::path& path, const Sha256Digest& manifest,
                                std::uint64_t limit = kRomfsCaptureLimit,
                                std::span<const std::string_view> include_prefixes = {},
                                RomfsCaptureSummary* summary = nullptr,
                                std::span<const std::filesystem::path> base_captures = {});

// Reads only ranges present in the capture. Uncaptured bytes report Errc::kNotFound.
Result<StoragePtr> ReplayRomfs(const std::filesystem::path& path, const Sha256Digest& manifest,
                               std::uint64_t limit = kRomfsCaptureLimit);
// Stacks captures with the same manifest and logical size. Overlapping bytes must agree.
Result<StoragePtr> ReplayRomfs(std::span<const std::filesystem::path> paths, const Sha256Digest& manifest,
                               std::uint64_t limit = kRomfsCaptureLimit);

}  // namespace biwa::nx
