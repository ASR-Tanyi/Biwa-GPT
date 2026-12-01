// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>

namespace biwa::runtime {

class GuestMemory;
struct IpcRequest;
struct IpcReply;

// Sessions belong to one headless process and are shared by all its loaded modules.
class Ipc {
   public:
    struct Connection {
        std::uint32_t result;
        std::uint32_t handle = 0;
    };

    Ipc(std::uint32_t bootstrap_thread_handle, std::array<char, 8> language_code);

    [[nodiscard]] Connection ConnectToNamedPort(const GuestMemory& memory, std::uint64_t name_address);
    [[nodiscard]] std::uint32_t SendSyncRequest(GuestMemory& memory, std::uint32_t handle, std::uint64_t buffer);
    [[nodiscard]] bool CloseHandle(std::uint32_t handle);

   private:
    enum class Service { kManager, kSettings };

    struct Session {
        std::uint32_t handle = 0;
        Service service = Service::kManager;
        bool registered = false;
        bool closed = false;
        // An empty optional denotes a plain session. Zero denotes a closed root in a converted session.
        std::optional<std::uint32_t> domain_root{};
    };

    [[nodiscard]] Session* Find(std::uint32_t handle);
    [[nodiscard]] Connection Open(Service service);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> Dispatch(const Session& session, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchControl(
        const Session& session, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchSettings(const IpcRequest& request) const;

    std::array<Session, 64> sessions_{};
    std::array<std::uint32_t, 2> language_code_{};
    std::uint32_t bootstrap_thread_handle_;
    std::uint32_t next_handle_ = 0x10000;
    std::uint32_t next_domain_id_ = 1;
};

}  // namespace biwa::runtime
