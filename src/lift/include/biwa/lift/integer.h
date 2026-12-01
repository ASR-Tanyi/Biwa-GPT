// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "biwa/a64/decoder.h"

namespace biwa::lift {

// Emit a form with shared typed lowering. Nullopt means a reserved encoding.
std::optional<std::string> EmitInteger(a64::Op op, std::uint32_t word, std::uint64_t address,
                                       std::string_view indent, std::string_view pc_base = {});

}  // namespace biwa::lift
