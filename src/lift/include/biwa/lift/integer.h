// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "biwa/a64/decoder.h"

namespace biwa::lift {

enum class IntegerEmitError { kUnsupported, kInvalidEncoding };

std::expected<std::string, IntegerEmitError> EmitInteger(a64::Op op, std::uint32_t word, std::uint64_t address,
                                                         std::string_view indent, std::string_view pc_base = {});
std::expected<std::string, IntegerEmitError> EmitMemory(a64::Op op, std::uint32_t word, std::uint64_t address,
                                                        std::string_view indent);

}  // namespace biwa::lift
