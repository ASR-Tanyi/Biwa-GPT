// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

#include "biwa/lift/functions.h"
#include "biwa/lift/profile.h"

namespace biwa::lift {

// Emits a native function for each analyzed guest function. The dispatch table maps
// guest block starts and call continuations to the corresponding native function.
std::string EmitModule(const Module& module, const Analysis& analysis, const PortRevision& port);

}  // namespace biwa::lift
