// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/core/executable.h"

#include <system_error>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace biwa {

Result<std::filesystem::path> ExecutablePath() {
#ifdef _WIN32
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (size == 0 || size >= path.size()) {
        return Failf(Errc::kIo, "cannot locate this executable (Windows error {})", GetLastError());
    }
    path.resize(size);
    return std::filesystem::path(std::move(path));
#else
    std::error_code error;
    auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return Failf(Errc::kIo, "cannot locate this executable: {}", error.message());
    }
    return path;
#endif
}

}  // namespace biwa
