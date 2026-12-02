// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <span>
#include <stdexcept>
#include <utility>

#include "biwa/core/error.h"
#include "biwa/lift/emitter.h"

namespace biwa::tools {

template <typename T>
T Checked(Result<T> result) {
    if (!result) {
        throw std::runtime_error(result.error().message());
    }
    return *std::move(result);
}

std::string LiftModule(lift::PortRevision port, const std::filesystem::path& input,
                       const std::filesystem::path& coverage = {}, const lift::ChunkSink& chunks = {});
void BuildGame(std::span<char* const> arguments);
void PrepareWorkspace(std::span<char* const> arguments);

}  // namespace biwa::tools
