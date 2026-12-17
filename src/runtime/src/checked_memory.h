// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "biwa/a64/decoder.h"
#include "biwa/runtime/module.h"

namespace biwa::runtime {
// Fallback already has the decoded opcode for this immutable instruction word.
BiwaNsoResult CheckedLoadStore(BiwaCpu* cpu, BiwaNsoContext* context, std::uint32_t word, a64::Op op);
}  // namespace biwa::runtime
