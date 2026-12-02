// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>

#include "biwa/core/sha256.h"
#include "biwa/graphics/frame.h"
#include "biwa/runtime/module.h"

namespace biwa::runtime {
struct BootOptions;
}

namespace biwa::game {

// Defined by the build driver and the selected port, respectively.
extern const Sha256Digest kGameManifest;
extern const std::span<const BiwaNsoProgram* const> kGamePrograms;
extern const graphics::FramePipeline kPortPipeline;
void ConfigurePortBoot(runtime::BootOptions& options);

}  // namespace biwa::game
