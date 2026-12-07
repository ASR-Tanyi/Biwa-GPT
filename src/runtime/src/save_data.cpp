// SPDX-License-Identifier: GPL-3.0-or-later

#include "save_data.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <new>
#include <random>
#include <system_error>
#include <utility>

#include "biwa/core/file.h"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace biwa::runtime {
namespace {

namespace fs = std::filesystem;

void CloseLock(std::intptr_t handle) {
#ifdef _WIN32
    CloseHandle(reinterpret_cast<HANDLE>(handle));
#else
    close(static_cast<int>(handle));
#endif
}

save::Result<std::intptr_t> LockSave(const fs::path& path) {
#ifdef _WIN32
    const auto lock = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                  FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return std::unexpected(error == ERROR_SHARING_VIOLATION ? save::kTargetLocked : save::kIoError);
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(lock, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        CloseHandle(lock);
        return std::unexpected(save::kIoError);
    }
    return reinterpret_cast<std::intptr_t>(lock);
#else
    const int lock = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0) {
        return std::unexpected(save::kIoError);
    }
    struct stat info{};
    if (fstat(lock, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(lock);
        return std::unexpected(save::kIoError);
    }
    if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
        const int error = errno;
        close(lock);
        return std::unexpected(error == EWOULDBLOCK ? save::kTargetLocked : save::kIoError);
    }
    return lock;
#endif
}

// Validate internal directories before any recursive operation, including Windows junctions.
fs::file_type EntryType(const fs::path& path) {
    const auto type = fs::symlink_status(path).type();
#ifdef _WIN32
    if (type != fs::file_type::not_found) {
        const auto attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return fs::file_type::symlink;
        }
    }
#endif
    return type;
}

bool DurableDirectory(const fs::path& path) {
#ifdef _WIN32
    // Publication uses write-through directory renames on Windows.
    (void)path;
    return true;
#else
    const int directory = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        return false;
    }
    int result;
    do {
        result = fsync(directory);
    } while (result != 0 && errno == EINTR);
    close(directory);
    return result == 0;
#endif
}

bool MoveDirectory(const fs::path& source, const fs::path& destination) {
#ifdef _WIN32
    return MoveFileExW(source.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
    fs::rename(source, destination);
    return true;
#endif
}

bool CopyTree(const fs::path& from, const fs::path& to, bool durable) {
    if (EntryType(from) != fs::file_type::directory || !fs::create_directory(to)) {
        return false;
    }
    for (const auto& entry : fs::directory_iterator(from)) {
        const auto next = to / entry.path().filename();
        switch (EntryType(entry.path())) {
            case fs::file_type::directory:
                if (!CopyTree(entry.path(), next, durable)) {
                    return false;
                }
                break;
            case fs::file_type::regular: {
                if (!fs::copy_file(entry.path(), next)) {
                    return false;
                }
                if (durable) {
                    auto file = OutputFile::OpenExisting(next);
                    if (!file || !file->Flush() || !file->Close()) {
                        return false;
                    }
                }
                break;
            }
            default:
                return false;
        }
    }
    return !durable || DurableDirectory(to);
}

bool MountDirectory(const fs::path& path) {
    const auto type = EntryType(path);
    return type == fs::file_type::directory ||
           (type == fs::file_type::not_found && (fs::create_directory(path) || EntryType(path) == fs::file_type::directory));
}

void RemoveTree(const fs::path& path) {
    const auto type = EntryType(path);
    if (type == fs::file_type::directory) {
        for (const auto& child : fs::directory_iterator(path)) {
            RemoveTree(child.path());
        }
    }
    if (type != fs::file_type::not_found) {
        fs::remove(path);
    }
}

bool SafeComponent(std::string_view item) {
    if (item.empty() || item.back() == '.' || item.back() == ' ' ||
        item.find_first_of("\\:\"*?<>|") != item.npos ||
        std::ranges::any_of(item, [](unsigned char c) { return c < 32; })) {
        return false;
    }
    auto name = std::string(item.substr(0, item.find('.')));
    std::ranges::transform(name, name.begin(), [](char c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; });
    constexpr std::array devices{"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    if (std::ranges::find(devices, name) != devices.end()) {
        return false;
    }
    if (name.starts_with("COM") || name.starts_with("LPT")) {
        const auto number = std::string_view(name).substr(3);
        return number != "¹" && number != "²" && number != "³" &&
               (number.size() != 1 || number.front() < '0' || number.front() > '9');
    }
    return true;
}

}  // namespace

SaveMount::SaveMount(fs::path root, fs::path working, std::intptr_t lock) noexcept
    : root_(std::move(root)), working_(std::move(working)), lock_(lock) {}

SaveMount::~SaveMount() { CloseLock(lock_); }

save::Result<std::shared_ptr<SaveMount>> SaveMount::Open(const fs::path& base, std::uint64_t program, save::AccountId uid) {
    try {
        if (base.empty() || program == 0) {
            return std::unexpected(save::kTargetNotFound);
        }
        fs::create_directories(base);
        const auto save_root = fs::canonical(base);
        const auto title = save_root / std::format("{:016x}", program);
        const auto accounts = title / "account";
        auto root = accounts / std::format("{:016x}{:016x}", uid[0], uid[1]);
        if (!MountDirectory(title) || !MountDirectory(accounts) || !MountDirectory(root)) {
            return std::unexpected(save::kIoError);
        }
        if (!DurableDirectory(save_root.parent_path()) || !DurableDirectory(save_root) ||
            !DurableDirectory(title) || !DurableDirectory(accounts)) {
            return std::unexpected(save::kIoError);
        }
        auto working = root / "1";
        const auto locked = LockSave(root / ".lock");
        if (!locked) {
            return std::unexpected(locked.error());
        }
        // Transfer the lock to the mount before touching either snapshot.
        auto mount = std::unique_ptr<SaveMount>(
            new (std::nothrow) SaveMount(std::move(root), std::move(working), *locked));
        if (!mount) {
            CloseLock(*locked);
            return std::unexpected(save::kIoError);
        }
        if (const auto recovery = mount->Recover(); !recovery) {
            return std::unexpected(recovery.error());
        }
        const auto working_type = EntryType(mount->working_);
        if (working_type != fs::file_type::directory && working_type != fs::file_type::not_found) {
            return std::unexpected(save::kIoError);
        }
        RemoveTree(mount->working_);
        if (!CopyTree(mount->root_ / "0", mount->working_, false)) {
            return std::unexpected(save::kIoError);
        }
        return std::shared_ptr<SaveMount>(std::move(mount));
    } catch (const fs::filesystem_error&) {
        return std::unexpected(save::kIoError);
    }
}

save::Result<void> SaveMount::Recover() {
    const auto committed = root_ / "0";
    const auto staging = root_ / "_";
    const auto previous = staging / "previous";
    const auto staged = EntryType(staging);
    const auto current = EntryType(committed);
    if (staged != fs::file_type::directory && staged != fs::file_type::not_found) {
        return std::unexpected(save::kIoError);
    }
    if (current == fs::file_type::not_found) {
        // Interruption between the two renames leaves the last commit in previous.
        if (staged == fs::file_type::directory) {
            if (EntryType(previous) != fs::file_type::directory ||
                !MoveDirectory(previous, committed) || !DurableDirectory(root_) || !DurableDirectory(staging)) {
                return std::unexpected(save::kIoError);
            }
        } else if (!fs::create_directory(committed) || !DurableDirectory(root_)) {
            return std::unexpected(save::kIoError);
        }
    } else if (current != fs::file_type::directory) {
        return std::unexpected(save::kIoError);
    }
    if (!DurableDirectory(root_)) {
        return std::unexpected(save::kIoError);
    }
    RemoveTree(staging);
    return {};
}

save::Result<void> SaveMount::Commit() {
    if (writers_ != 0) {
        return std::unexpected(save::kWriterStillOpen);
    }
    try {
        if (const auto recovery = Recover(); !recovery) {
            return recovery;
        }
        const auto staging = root_ / "_";
        const auto committed = root_ / "0";
        const auto previous = staging / "previous";
        const auto next = staging / "next";
        if (!fs::create_directory(staging) || !CopyTree(working_, next, true) ||
            !DurableDirectory(staging) || !DurableDirectory(root_)) {
            return std::unexpected(save::kIoError);
        }
        if (!MoveDirectory(committed, previous) || !DurableDirectory(staging) || !DurableDirectory(root_) ||
            !MoveDirectory(next, committed) || !DurableDirectory(staging) || !DurableDirectory(root_)) {
            return std::unexpected(save::kIoError);
        }
        // The new snapshot is published. Leave cleanup to recovery if removal fails.
        try {
            RemoveTree(staging);
        } catch (const fs::filesystem_error&) {
            // The committed directory and its parent are already durable.
        }
        return {};
    } catch (const fs::filesystem_error&) {
        return std::unexpected(save::kIoError);
    }
}

save::Result<fs::path> SaveMount::Resolve(std::string_view path) const {
    if (path.empty() || path.front() != '/') {
        return std::unexpected(save::kPermissionDenied);
    }
    if (EntryType(working_) != fs::file_type::directory) {
        return std::unexpected(save::kIoError);
    }
    auto resolved = working_;
    for (path.remove_prefix(1); !path.empty();) {
        const auto slash = path.find('/');
        const auto component = path.substr(0, slash);
        if (!SafeComponent(component)) {
            return std::unexpected(save::kPermissionDenied);
        }
        resolved /= fs::path(std::u8string(component.begin(), component.end()));
        const auto type = EntryType(resolved);
        if (type != fs::file_type::regular && type != fs::file_type::directory && type != fs::file_type::not_found) {
            return std::unexpected(save::kPermissionDenied);
        }
        if (slash == path.npos) {
            break;
        }
        path.remove_prefix(slash + 1);
    }
    return resolved;
}

void SaveMount::AddFile(const fs::path& path, bool writer) {
    ++open_files_[path];
    writers_ += writer;
}

void SaveMount::RemoveFile(const fs::path& path, bool writer) {
    const auto found = open_files_.find(path);
    if (--found->second == 0) {
        open_files_.erase(found);
    }
    writers_ -= writer;
}

bool SaveMount::InUse(const fs::path& path) const {
    if (path == working_) {
        return !open_files_.empty();
    }
    for (const auto& [file, count] : open_files_) {
        for (auto child = file; child != working_; child = child.parent_path()) {
            std::error_code ignored;
            if (child == path || fs::equivalent(child, path, ignored)) {
                return true;
            }
        }
    }
    return false;
}

SaveStore::SaveStore(fs::path root, bool ephemeral)
    : root_(ephemeral ? fs::path{} : std::move(root)), ephemeral_(ephemeral) {}
SaveStore::~SaveStore() {
    if (ephemeral_ && !root_.empty()) {
        try {
            RemoveTree(root_);
        } catch (const fs::filesystem_error&) {
            // The temporary directory can be cleaned up after the process exits.
        }
    }
}

save::Result<std::shared_ptr<SaveMount>> SaveStore::Open(std::uint64_t program, save::AccountId uid) {
    if (ephemeral_ && root_.empty()) {
        try {
            const auto base = fs::temp_directory_path();
            std::random_device random;
            for (unsigned i = 0; i < 8 && root_.empty(); ++i) {
                const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
                auto path = base / std::format("biwa-save-{}-{:08x}", stamp, random());
                if (fs::create_directory(path)) {
                    root_ = std::move(path);
                }
            }
#ifdef _WIN32
            // Inherit the current user's temporary directory ACL.
#else
            if (!root_.empty()) {
                fs::permissions(root_, fs::perms::owner_all, fs::perm_options::replace);
            }
#endif
        } catch (const std::exception&) {
            return std::unexpected(save::kIoError);
        }
    }
    return SaveMount::Open(root_, program, uid);
}

SaveFile::SaveFile(std::shared_ptr<SaveMount> owner_, fs::path path_, std::uint32_t mode_)
    : owner(std::move(owner_)), path(std::move(path_)), mode(mode_) {
    owner->AddFile(path, (mode & save::kWrite) != 0);
}
SaveFile::~SaveFile() { owner->RemoveFile(path, (mode & save::kWrite) != 0); }

}  // namespace biwa::runtime
