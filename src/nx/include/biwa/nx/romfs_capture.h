// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "biwa/core/sha256.h"
#include "biwa/nx/storage.h"

namespace biwa::nx {

inline constexpr std::uint64_t kRomfsCaptureLimit = 64 * 1024 * 1024;

// Writes each byte first read from the source at most once. The capture keeps the source's
// logical size and pins the play folder's compiled manifest identity.
Result<StoragePtr> CaptureRomfs(StoragePtr source, const std::filesystem::path& path, const Sha256Digest& manifest,
                                std::uint64_t limit = kRomfsCaptureLimit);

// Reads only ranges present in the capture. Uncaptured bytes report Errc::kNotFound.
Result<StoragePtr> ReplayRomfs(const std::filesystem::path& path, const Sha256Digest& manifest);

}  // namespace biwa::nx
