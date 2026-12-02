// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

#include "biwa/core/error.h"

namespace biwa {

Result<std::filesystem::path> ExecutablePath();

}  // namespace biwa
