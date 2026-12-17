// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

#include "biwa/core/file.h"
#include "biwa/runtime/boot.h"
#include "biwa/runtime/memory.h"
#include "ipc.h"

namespace {
namespace fs = std::filesystem;
using namespace biwa::runtime;
constexpr std::uint64_t kTitle = 0x0100000000000010;
constexpr save::AccountId kUid{1, 0};
constexpr std::uint64_t kBuffer = 0x10000;
constexpr std::uint64_t kPath = 0x11000;
constexpr std::uint64_t kData = 0x12000;
constexpr std::uint64_t kReceive = 0x24000;
constexpr std::size_t kLength = 0x11000;

struct Temp {
    fs::path path;
    ~Temp() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

bool Write(const fs::path& path, std::string_view text) {
    return biwa::WriteFileAtomic(path, std::as_bytes(std::span(text))).has_value();
}

bool IsText(const fs::path& path, std::string_view value) {
    const auto actual = biwa::ReadFileText(path);
    return actual && *actual == value;
}

bool CheckSnapshots(const fs::path& root) {
    fs::path account;
    {
        auto mounted = SaveMount::Open(root, kTitle, kUid);
        if (!mounted) {
            return false;
        }
        const auto& mount = *mounted;
        account = mount->root().parent_path();
        auto second = SaveMount::Open(root, kTitle, kUid);
        if (second || second.error() != save::kTargetLocked || mount->Resolve("/../outside") ||
            mount->Resolve("/file:stream") || !Write(mount->root() / "file", "first")) {
            return false;
        }
        {
            SaveFile open(mount, mount->root() / "file", save::kWrite);
            auto rejected = mount->Commit();
            if (rejected || rejected.error() != save::kWriterStillOpen || fs::exists(account / "0" / "file")) {
                return false;
            }
        }
        if (!mount->Commit() || !IsText(account / "0" / "file", "first") ||
            !Write(mount->root() / "file", "discard")) {
            return false;
        }
    }

    // Interrupt publication after retiring 0, with the staged replacement still unpublished.
    fs::create_directories(account / "_" / "next");
    fs::rename(account / "0", account / "_" / "previous");
    if (!Write(account / "_" / "next" / "file", "unpublished")) {
        return false;
    }
    {
        auto mounted = SaveMount::Open(root, kTitle, kUid);
        if (!mounted || fs::exists(account / "_") || !IsText((*mounted)->root() / "file", "first")) {
            return false;
        }
    }
    // Interrupt cleanup after installing the new snapshot.
    fs::create_directory(account / "_");
    fs::rename(account / "0", account / "_" / "previous");
    fs::create_directory(account / "0");
    if (!Write(account / "0" / "file", "published")) {
        return false;
    }
    fs::path ephemeral;
    {
        SaveStore store(root, true);
        const auto temp = store.Open(kTitle, kUid);
        if (!temp || fs::exists((*temp)->root() / "file")) {
            return false;
        }
        ephemeral = (*temp)->root().parent_path().parent_path().parent_path().parent_path();
    }
    const auto mounted = SaveMount::Open(root, kTitle, kUid);
    const auto other = SaveMount::Open(root, kTitle, {2, 0});
    return mounted && other && !fs::exists(ephemeral) && !fs::exists(account / "_") &&
           !fs::exists((*other)->root() / "file") && IsText((*mounted)->root() / "file", "published");
}

struct IpcClient {
    explicit IpcClient(const fs::path& root)
        : ipc(kMainThreadHandle, {'e', 'n', '-', 'U', 'S'}, {}, 1, {}, kTitle, root) {}

    bool Call(std::uint32_t handle, std::uint32_t command, std::span<const std::uint32_t> payload = {},
              std::uint32_t domain = 0, std::size_t path_size = 0, std::size_t send = 0, std::size_t receive = 0,
              std::uint32_t tag = 4, std::uint32_t alias_mode = 0) {
        std::array<std::uint32_t, 64> packet{};
        packet[0] = tag | (path_size ? 1u << 16 : 0) | (send ? 1u << 20 : 0) | (receive ? 1u << 24 : 0);
        packet[1] = static_cast<std::uint32_t>(8 + payload.size() + (domain ? 4 : 0));
        std::size_t start = 2;
        if (path_size) {
            packet[start] = static_cast<std::uint32_t>(path_size << 16);
            packet[start + 1] = kPath;
            start += 2;
        }
        if (send) {
            packet[start] = static_cast<std::uint32_t>(send);
            packet[start + 1] = kData;
            packet[start + 2] = alias_mode;
            start += 3;
        }
        if (receive) {
            packet[start] = static_cast<std::uint32_t>(receive);
            packet[start + 1] = kReceive;
            packet[start + 2] = alias_mode;
            start += 3;
        }
        start = (start + 3) & ~std::size_t{3};
        if (domain) {
            packet[start] = static_cast<std::uint32_t>(((4 + payload.size()) * 4 << 16) | 1);
            packet[start + 1] = domain;
            start += 4;
        }
        packet[start] = 0x49434653;
        packet[start + 2] = command;
        std::ranges::copy(payload, packet.begin() + start + 4);
        return Send(handle, packet);
    }

    bool Send(std::uint32_t handle, std::span<const std::uint32_t> packet) {
        IpcCall call;
        const auto wrote = memory.Write(kBuffer, std::as_bytes(packet));
        const auto result = wrote ? ipc.SendSyncRequest(memory, handle, kBuffer, &call) : UINT32_MAX;
        if (result != 0) {
            std::cerr << std::format("{} command {} returned transport result {:#x}\n",
                                     call.service, call.command.value_or(999), result);
        }
        return result == 0 && memory.Read(kBuffer, std::as_writable_bytes(std::span(reply)));
    }

    bool SetPath(std::string_view path) {
        std::array<char, save::kMaxPath> buffer{};
        std::ranges::copy(path, buffer.begin());
        return memory.Write(kPath, std::as_bytes(std::span(buffer)));
    }

    GuestMemory memory{0x100000};
    Ipc ipc;
    std::array<std::uint32_t, 64> reply{};
};

bool CheckIpc(const fs::path& root, bool fastmem) {
    IpcClient client(root);
    auto& [memory, ipc, reply] = client;
    constexpr char sm[] = "sm:";
    constexpr std::array get_fsp{0x2d707366u, 0x00767273u};
    constexpr std::array initialize{4u, 0x8000000au, 1u, 0u, 0u, 0u, 0u, 0u, 0x49434653u, 0u, 1u, 0u, 0u, 0u, 0u};
    if ((fastmem && !memory.ReserveFastmem()) ||
        !memory.Map(kBuffer, 0x28000, GuestAccess::kRead | GuestAccess::kWrite) ||
        !memory.Write(kPath, std::as_bytes(std::span(sm)))) {
        return false;
    }
    const auto sm_handle = ipc.ConnectToNamedPort(memory, kPath);
    auto register_sm = initialize;
    register_sm[10] = 0;
    if (sm_handle.result || !client.Send(sm_handle.handle, register_sm) || reply[6] ||
        !client.Call(sm_handle.handle, 1, get_fsp) || reply[6]) {
        return false;
    }
    const auto fsp = reply[3];
    if (!client.Call(fsp, 3, {}, 0, 0, 0, 0, 5) || reply[6] || reply[8] < 2 * save::kMaxPath ||
        !client.Send(fsp, initialize) || reply[6] || !client.Call(fsp, 0, {}, 0, 0, 0, 0, 5) || reply[6]) {
        return false;
    }
    const auto root_id = reply[8];
    std::array<std::uint32_t, 18> attributes{};
    attributes[0] = attributes[4] = attributes[10] = 1;
    if (!client.Call(fsp, 51, attributes, root_id) || reply[10] || reply[4] != 1) {
        return false;
    }
    const auto save_id = reply[12];
    const auto call_fs = [&](unsigned command, std::span<const std::uint32_t> payload = {}, bool path = true) {
        return client.Call(fsp, command, payload, save_id, path ? save::kMaxPath : 0);
    };
    if (!client.Call(fsp, 51, attributes, root_id) || reply[10] != save::kTargetLocked || reply[4] != 0 ||
        !client.SetPath("/../bad") || !call_fs(7) || reply[10] != save::kPermissionDenied ||
        !client.SetPath("/sub") || !call_fs(2) || reply[10] ||
        !client.SetPath("/sub/file") || !call_fs(0, std::array{0u, 0u, 0u, 0u}) || reply[10] ||
        !call_fs(8, std::array{7u}) || reply[10]) {
        return false;
    }
    const auto file = reply[12];
    // Copy the domain file handle to a plain session. Closing the domain ID alone leaves its writer open.
    constexpr std::array close_object{4u, 8u, 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u};
    auto close_file = close_object;
    close_file[5] = file;
    if (!client.Call(fsp, 1, std::array{file}, 0, 0, 0, 0, 5) || reply[6] || reply[2] != 0x20) {
        return false;
    }
    const auto plain_file = reply[3];
    std::vector<std::byte> bytes(kLength, std::byte{0xa5}), received(kLength);
    const std::array range{0u, 0u, 0u, 0u, static_cast<std::uint32_t>(kLength), 0u};
    if (!client.Send(fsp, close_file) || reply[10] ||
        !memory.Write(kData, bytes) || !client.Call(plain_file, 1, range, 0, 0, kLength, 0, 4, fastmem) || reply[6] ||
        !client.Call(plain_file, 0, range, 0, 0, 0, kLength, 4, fastmem) || reply[6] || reply[8] != kLength ||
        !memory.Read(kReceive, received) || bytes != received ||
        !client.SetPath("/") || !call_fs(13) || reply[10] != save::kTargetLocked ||
        !call_fs(10, {}, false) || reply[10] != save::kWriterStillOpen ||
        !ipc.CloseHandle(plain_file) || !call_fs(10, {}, false) || reply[10]) {
        return false;
    }
    if (!client.SetPath("/sub") || !call_fs(9, std::array{2u}) || reply[10]) {
        return false;
    }
    const auto directory = reply[12];
    SaveDirectoryEntry entry;
    if (!client.Call(fsp, 0, {}, directory, 0, 0, sizeof(entry)) || reply[10] || reply[12] != 1 ||
        !memory.Read(kReceive, std::as_writable_bytes(std::span(&entry, 1))) ||
        entry.type != 1 || entry.size != kLength || std::string_view(entry.name.data()) != "file" ||
        !client.Call(fsp, 0, {}, directory, 0, 0, sizeof(entry)) || reply[10] || reply[12] != 0 ||
        !ipc.CloseHandle(fsp)) {
        return false;
    }
    const auto mounted = SaveMount::Open(root, kTitle, kUid);
    if (!mounted) {
        return false;
    }
    const auto committed = biwa::ReadFileBytes((*mounted)->root() / "sub" / "file");
    return committed && *committed == bytes;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string_view(argv[1]) == "--save-dir") {
        const fs::path root(argv[2]);
        const std::string_view command(argv[3]);
        if (command == "commit") {
            if (!CheckIpc(root, false)) return 1;
            auto mounted = SaveMount::Open(root, kTitle, kUid);
            return mounted && Write((*mounted)->root() / "sub" / "file", "uncommitted") ? 0 : 1;
        }
        if (command == "reload") {
            auto mounted = SaveMount::Open(root, kTitle, kUid);
            if (!mounted) return 1;
            const auto bytes = biwa::ReadFileBytes((*mounted)->root() / "sub" / "file");
            return bytes && *bytes == std::vector<std::byte>(kLength, std::byte{0xa5}) ? 0 : 1;
        }
        return 2;
    }
    if (argc != 2) {
        return 2;
    }
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = fs::path(argv[1]) / std::format("biwa-save-test-{}", nonce);
    if (!fs::create_directory(path)) {
        return 1;
    }
    Temp temporary{path};
    if (!CheckSnapshots(temporary.path / "snapshots")) {
        std::cerr << "Save snapshot recovery, mount exclusivity, or account isolation failed\n";
        return 1;
    }
    if (!CheckIpc(temporary.path / "checked", false) || !CheckIpc(temporary.path / "fastmem", true)) {
        std::cerr << "Save IPC mount, file operations, or commit validation failed\n";
        return 1;
    }
    return 0;
}
