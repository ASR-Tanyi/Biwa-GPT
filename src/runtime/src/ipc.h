// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <mutex>

#include "biwa/nx/storage.h"

namespace biwa::runtime {

class GuestMemory;
struct IpcRequest;
struct IpcReply;
inline constexpr std::uint64_t kHidSharedMemorySize = 0x40000;
enum class IpcService {
    kManager, kSettings, kFilesystem, kStorage, kTime, kSystemClock, kSteadyClock, kTimeZone, kApm, kApmSession,
    kAppletRoot, kAppletProxy, kAppletFunctions, kAppletLibrary, kAppletCommon, kAppletSelf, kAppletWindow,
    kAppletAudio, kAppletDisplay, kAppletDebug, kIdleEvent,
    kHid, kHidResource, kHidSharedMemory,
    kViRoot, kViApplication, kBinder,
};

// Sessions belong to one headless process and are shared by all its loaded modules.
class Ipc {
   public:
    struct Connection {
        std::uint32_t result;
        std::uint32_t handle = 0;
    };

    Ipc(std::uint32_t bootstrap_thread_handle, std::array<char, 8> language_code, nx::StoragePtr romfs,
        std::uint64_t process_id);

    [[nodiscard]] Connection ConnectToNamedPort(const GuestMemory& memory, std::uint64_t name_address);
    [[nodiscard]] std::uint32_t SendSyncRequest(GuestMemory& memory, std::uint32_t handle, std::uint64_t buffer);
    [[nodiscard]] bool CloseHandle(std::uint32_t handle);
    [[nodiscard]] bool IsIdleEvent(std::uint32_t handle) const;
    [[nodiscard]] bool IsHidSharedMemory(std::uint32_t handle) const;

   private:
    struct Session {
        std::uint32_t handle = 0;
        IpcService service = IpcService::kManager;
        bool registered = false;
        bool closed = false;
        bool domain = false;
    };

    struct DomainObject {
        std::uint32_t id = 0;
        std::uint32_t owner = 0;
        IpcService service = IpcService::kManager;
    };

    [[nodiscard]] Session* Find(std::uint32_t handle);
    [[nodiscard]] bool HasHandle(std::uint32_t handle, IpcService service) const;
    [[nodiscard]] bool CloseLocked(std::uint32_t handle);
    [[nodiscard]] Connection Open(IpcService service, bool registered = false);
    [[nodiscard]] DomainObject* FindDomainObject(std::uint32_t owner, std::uint32_t id);
    [[nodiscard]] IpcReply StageDomainObject(IpcService service) const;
    void CloseDomainObjects(std::uint32_t owner);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> Dispatch(
        const Session& session, const IpcRequest& request, GuestMemory& memory, std::uint64_t address,
        std::unique_lock<std::mutex>& lock);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchControl(
        const Session& session, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchSettings(const IpcRequest& request) const;
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchFilesystem(
        const Session& session, const IpcRequest& request, const GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchStorage(const IpcRequest& request,
                                                                        GuestMemory& memory) const;
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchTime(IpcService service, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchApplet(IpcService service, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchDisplay(IpcService service, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchBinder(const IpcRequest& request, const GuestMemory& memory);

    mutable std::mutex mutex_;
    std::array<Session, 64> sessions_{};
    std::array<DomainObject, 128> objects_{};
    std::array<std::uint32_t, 2> language_code_{};
    nx::StoragePtr romfs_;
    std::uint64_t process_id_;
    std::uint32_t bootstrap_thread_handle_;
    std::uint32_t next_handle_ = 0x10000;
    std::uint32_t next_domain_id_ = 1;
    bool display_open_ = false;
    bool managed_layer_ = false;
    bool layer_open_ = false;
    bool producer_connected_ = false;
    std::array<std::uint32_t, 2> producer_references_{};
};

}  // namespace biwa::runtime
