// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "biwa/lift/functions.h"
#include "biwa/lift/profile.h"

namespace biwa::lift {

// Emits a native function for each analyzed guest function. The dispatch table maps
// guest block starts and call continuations to the corresponding native function.
std::string EmitModule(const Module& module, const Analysis& analysis, const PortRevision& port);

inline constexpr std::uint64_t kCodeChunkSize = UINT64_C(1) << 20;
using ChunkSink = std::function<void(std::uint64_t start, std::string_view source)>;

// Writes code chunks in address order and returns the dispatch descriptor's C source.
std::string EmitModuleChunks(const Module& module, const Analysis& analysis, const PortRevision& port,
                             const ChunkSink& write_chunk, std::uint64_t chunk_size = kCodeChunkSize);

}  // namespace biwa::lift
