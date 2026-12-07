// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <string_view>
#include <variant>
#include <vector>

#include "horizon_result.h"

namespace biwa::runtime {

namespace save {
constexpr auto kPathNotFound = HorizonResult(2, 1);
constexpr auto kPathAlreadyExists = HorizonResult(2, 2);
constexpr auto kTargetLocked = HorizonResult(2, 7);
constexpr auto kTargetNotFound = HorizonResult(2, 1002);
constexpr auto kIoError = HorizonResult(2, 5305);
constexpr auto kInvalidOffset = HorizonResult(2, 6061);
constexpr auto kInvalidSize = HorizonResult(2, 6062);
constexpr auto kWriterStillOpen = HorizonResult(2, 6457);
constexpr auto kPermissionDenied = HorizonResult(2, 6400);
constexpr auto kRead = 1u;
constexpr auto kWrite = 2u;
constexpr auto kAppend = 4u;
constexpr auto kDirectoryNoSize = 1u << 31;
constexpr auto kMaxPath = 0x301;
using AccountId = std::array<std::uint64_t, 2>;
template <typename T> using Result = std::expected<T, std::uint32_t>;
}  // namespace save

class SaveMount {
   public:
    static save::Result<std::shared_ptr<SaveMount>> Open(const std::filesystem::path& base, std::uint64_t program,
                                                         save::AccountId uid);
    ~SaveMount();
    SaveMount(const SaveMount&) = delete;
    SaveMount& operator=(const SaveMount&) = delete;

    const std::filesystem::path& root() const { return working_; }
    save::Result<std::filesystem::path> Resolve(std::string_view path) const;
    save::Result<void> Commit();
    void AddFile(const std::filesystem::path& path, bool writer);
    void RemoveFile(const std::filesystem::path& path, bool writer);
    bool InUse(const std::filesystem::path& path) const;

   private:
    SaveMount(std::filesystem::path root, std::filesystem::path working, std::intptr_t lock) noexcept;
    save::Result<void> Recover();

    std::filesystem::path root_;
    std::filesystem::path working_;
    std::intptr_t lock_;
    // These objects are accessed under the owning IPC server's lock.
    std::map<std::filesystem::path, std::size_t> open_files_;
    std::size_t writers_ = 0;
};

class SaveStore {
   public:
    SaveStore(std::filesystem::path root, bool ephemeral);
    ~SaveStore();
    SaveStore(const SaveStore&) = delete;
    SaveStore& operator=(const SaveStore&) = delete;
    save::Result<std::shared_ptr<SaveMount>> Open(std::uint64_t program, save::AccountId uid);

   private:
    std::filesystem::path root_;
    bool ephemeral_;
};

struct SaveFile {
    SaveFile(std::shared_ptr<SaveMount> owner, std::filesystem::path path, std::uint32_t mode);
    ~SaveFile();
    SaveFile(const SaveFile&) = delete;
    SaveFile& operator=(const SaveFile&) = delete;

    std::shared_ptr<SaveMount> owner;
    std::filesystem::path path;
    std::uint32_t mode;
};

struct SaveDirectoryEntry {
    std::array<char, save::kMaxPath> name{};
    std::array<std::byte, 3> padding{};
    std::uint32_t type = 0;
    std::uint64_t size = 0;
};
static_assert(sizeof(SaveDirectoryEntry) == 0x310 && offsetof(SaveDirectoryEntry, type) == 0x304 &&
              offsetof(SaveDirectoryEntry, size) == 0x308);

struct SaveDirectory {
    std::shared_ptr<SaveMount> owner;
    std::vector<SaveDirectoryEntry> entries;
    std::size_t position = 0;
};

using SaveObject = std::variant<std::monostate, std::shared_ptr<SaveMount>,
                                std::shared_ptr<SaveFile>, std::shared_ptr<SaveDirectory>>;

}  // namespace biwa::runtime
