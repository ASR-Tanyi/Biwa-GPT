// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#include "biwa/nx/keys.h"
#include "biwa/nx/pfs0.h"

namespace biwa::nx {

struct NspProgram {
    Pfs0 exefs;
    StoragePtr romfs;  // Empty for a program without a RomFS section.
};

// Opens the primary program of a single base application. Section reads verify the NCA hashes.
Result<NspProgram> OpenBaseNsp(StoragePtr storage, const KeySet& keys, std::uint64_t title_id);

}  // namespace biwa::nx
