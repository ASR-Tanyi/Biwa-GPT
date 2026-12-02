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

// Opens the effective primary program of a base application and its optional update.
// Section reads verify the effective NCA hashes, including bytes used from the base.
Result<NspProgram> OpenBaseNsp(StoragePtr storage, const KeySet& keys, std::uint64_t title_id,
                               StoragePtr update = {});

}  // namespace biwa::nx
