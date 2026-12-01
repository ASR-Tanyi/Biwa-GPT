// SPDX-License-Identifier: GPL-3.0-or-later

#include "ipc.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include "biwa/runtime/boot.h"
#include "biwa/runtime/memory.h"
#include "horizon_result.h"

namespace biwa::runtime {

enum class IpcProtocol { kCmif, kTipc };
enum class IpcRequestType { kClose, kRequest, kControl, kCloseObject };

struct IpcRequest {
    IpcProtocol protocol;
    IpcRequestType type;
    std::uint32_t command = 0;
    bool sends_pid = false;
    std::span<const std::uint32_t> payload{};
    std::optional<std::uint32_t> domain_object{};
};

struct IpcReply {
    std::uint32_t result = 0;
    std::uint32_t move_handle = 0;
    std::array<std::uint32_t, 2> payload{};
    std::size_t payload_words = 0;
    std::optional<bool> registration{};
    std::optional<std::uint32_t> domain_root{};
};

namespace {

constexpr auto kInvalidArgument = KernelResult(14);
constexpr auto kOutOfHandles = KernelResult(105);
constexpr auto kOutOfRange = KernelResult(119);
constexpr auto kPortNotFound = KernelResult(121);
constexpr auto kSessionClosed = KernelResult(123);
constexpr auto kUnsupported = KernelResult(127);
constexpr auto kInvalidClient = HorizonResult(21, 2);
constexpr auto kInvalidServiceName = HorizonResult(21, 6);
constexpr auto kServiceNotRegistered = HorizonResult(21, 7);
constexpr auto kPreconditionViolation = HorizonResult(10, 3);
constexpr auto kUnknownCommand = HorizonResult(10, 221);
constexpr auto kTargetNotFound = HorizonResult(10, 261);
constexpr auto kOutOfDomains = HorizonResult(11, 200);
constexpr auto kTargetNotDomain = HorizonResult(11, 491);
constexpr auto kDomainObjectNotFound = HorizonResult(11, 492);
constexpr auto kTipcInvalidMethod = HorizonResult(35, 10);

constexpr std::uint16_t kCmifClose = 2;
constexpr std::uint16_t kCmifRequest = 4;
constexpr std::uint16_t kCmifControl = 5;
constexpr std::uint16_t kTipcClose = 0xf;
constexpr std::uint16_t kTipcCommandBase = 0x10;
constexpr std::uint32_t kHasSpecialHeader = 1u << 31;
constexpr std::uint32_t kRawWordCountMask = 0x3ff;
constexpr std::uint32_t kSendPid = 1;
constexpr std::uint32_t kMoveOneHandle = 1u << 5;
constexpr std::uint32_t kCmifInMagic = 0x49434653;   // SFCI
constexpr std::uint32_t kCmifOutMagic = 0x4f434653;  // SFCO
constexpr std::size_t kHipcHeaderWords = 2;
constexpr std::size_t kCmifHeaderWords = 4;
constexpr std::size_t kCmifPaddingWords = 4;
constexpr std::size_t kDomainHeaderWords = 4;
constexpr std::uint32_t kDomainSendMessage = 1;
constexpr std::uint32_t kDomainCloseObject = 2;
constexpr std::uint32_t kConvertCurrentObjectToDomain = 0;
constexpr std::uint32_t kCopyFromCurrentDomain = 1;
constexpr std::uint32_t kQueryPointerBufferSize = 3;

// The first 0x100 bytes of the TLR contain the HIPC command buffer.
using CommandBuffer = std::array<std::uint32_t, 0x100 / sizeof(std::uint32_t)>;

std::expected<IpcRequest, std::uint32_t> ParseRequest(const CommandBuffer& buffer, bool is_domain) {
    const auto tag = static_cast<std::uint16_t>(buffer[0]);
    const auto flags = buffer[1];
    if ((buffer[0] >> 16) != 0 || (flags & ~(kHasSpecialHeader | kRawWordCountMask)) != 0) {
        return std::unexpected(kUnsupported);  // Buffer descriptors and receive lists.
    }
    const bool sends_pid = (flags & kHasSpecialHeader) != 0;
    if (sends_pid && buffer[kHipcHeaderWords] != kSendPid) {
        return std::unexpected(kUnsupported);  // The only supported input descriptor is a PID.
    }
    const std::size_t raw_words = flags & kRawWordCountMask;
    const std::size_t raw_start = kHipcHeaderWords + (sends_pid ? 3 : 0);
    if (raw_words > buffer.size() - raw_start) {
        return std::unexpected(kInvalidArgument);
    }
    if (tag == kCmifClose || tag == kTipcClose) {
        if (sends_pid || raw_words != 0) {
            return std::unexpected(kInvalidArgument);
        }
        return IpcRequest{
            .protocol = tag == kTipcClose ? IpcProtocol::kTipc : IpcProtocol::kCmif,
            .type = IpcRequestType::kClose,
        };
    }
    if (tag >= kTipcCommandBase) {
        return IpcRequest{
            .protocol = IpcProtocol::kTipc, .type = IpcRequestType::kRequest,
            .command = static_cast<std::uint32_t>(tag - kTipcCommandBase), .sends_pid = sends_pid,
            .payload = std::span(buffer).subspan(raw_start, raw_words),
        };
    }
    if (tag != kCmifRequest && tag != kCmifControl) {
        return std::unexpected(kUnsupported);
    }

    // The special header and PID occupy three words. CMIF begins on the next
    // 16-byte boundary and divides its 16 bytes of padding around the message.
    const std::size_t cmif_start = (raw_start + 3) & ~std::size_t{3};
    if (raw_words < kCmifPaddingWords) {
        return std::unexpected(kInvalidArgument);
    }
    auto cmif = std::span(buffer).subspan(cmif_start, raw_words - kCmifPaddingWords);
    std::optional<std::uint32_t> domain_object;
    if (is_domain && tag == kCmifRequest) {
        if (cmif.size() < kDomainHeaderWords || cmif[1] == 0) {
            return std::unexpected(kInvalidArgument);
        }
        const auto header = cmif[0];
        domain_object = cmif[1];
        cmif = cmif.subspan(kDomainHeaderWords);
        const auto operation = header & 0xff;
        const auto object_count = (header >> 8) & 0xff;
        const auto data_size = header >> 16;
        if (object_count != 0) {
            return std::unexpected(kUnsupported);  // Input object arrays.
        }
        if (data_size != cmif.size_bytes()) {
            return std::unexpected(kInvalidArgument);
        }
        if (operation == kDomainCloseObject && !sends_pid && cmif.empty()) {
            return IpcRequest{.protocol = IpcProtocol::kCmif, .type = IpcRequestType::kCloseObject,
                              .domain_object = domain_object};
        }
        if (operation != kDomainSendMessage) {
            return std::unexpected(kInvalidArgument);
        }
    }
    if (cmif.size() < kCmifHeaderWords || cmif[0] != kCmifInMagic || cmif[1] != 0) {
        return std::unexpected(kInvalidArgument);
    }
    return IpcRequest{
        .protocol = IpcProtocol::kCmif, .type = tag == kCmifControl ? IpcRequestType::kControl : IpcRequestType::kRequest,
        .command = cmif[2], .sends_pid = sends_pid,
        .payload = cmif.subspan(kCmifHeaderWords), .domain_object = domain_object,
    };
}

bool WriteReply(GuestMemory& memory, std::uint64_t address, const IpcRequest& request, const IpcReply& reply) {
    CommandBuffer buffer{};
    std::size_t raw_start = kHipcHeaderWords;
    if (reply.move_handle != 0) {
        buffer[1] = kHasSpecialHeader;
        buffer[2] = kMoveOneHandle;
        buffer[3] = reply.move_handle;
        raw_start += 2;
    }
    std::size_t payload_start;
    if (request.protocol == IpcProtocol::kTipc) {
        // TIPC replies echo the method tag and put the result in the first raw word.
        buffer[0] = kTipcCommandBase + request.command;
        buffer[raw_start] = reply.result;
        payload_start = raw_start + 1;
    } else {
        // The zero-initialized domain header advertises zero output objects.
        const std::size_t aligned_start = (raw_start + 3) & ~std::size_t{3};
        const std::size_t cmif_start = aligned_start + (request.domain_object ? kDomainHeaderWords : 0);
        buffer[cmif_start] = kCmifOutMagic;
        buffer[cmif_start + 2] = reply.result;
        payload_start = cmif_start + kCmifHeaderWords;
    }
    const std::size_t end = payload_start + reply.payload_words;
    buffer[1] |= static_cast<std::uint32_t>(end - raw_start);
    std::ranges::copy(std::span(reply.payload).first(reply.payload_words), buffer.begin() + payload_start);
    return memory.Write(address, std::as_bytes(std::span(buffer).first(end)));
}

}  // namespace

Ipc::Ipc(std::uint32_t bootstrap_thread_handle, std::array<char, 8> language_code)
    : language_code_(std::bit_cast<decltype(language_code_)>(language_code)),
      bootstrap_thread_handle_(bootstrap_thread_handle) {}

Ipc::Session* Ipc::Find(std::uint32_t handle) {
    const auto session = std::ranges::find(sessions_, handle, &Session::handle);
    return handle != 0 && session != sessions_.end() ? &*session : nullptr;
}

Ipc::Connection Ipc::Open(Service service) {
    const auto free = std::ranges::find(sessions_, 0u, &Session::handle);
    if (next_handle_ == bootstrap_thread_handle_) {
        ++next_handle_;
    }
    if (free == sessions_.end() || next_handle_ >= kCurrentThreadHandle) {
        return {kOutOfHandles};
    }
    *free = Session{.handle = next_handle_++, .service = service};
    return {0, free->handle};
}

Ipc::Connection Ipc::ConnectToNamedPort(const GuestMemory& memory, std::uint64_t name_address) {
    std::array<char, 12> name{};
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (!memory.Read(name_address + i, std::as_writable_bytes(std::span(&name[i], 1)))) {
            return {kResultInvalidPointer};
        }
        if (name[i] == '\0') {
            return std::string_view(name.data(), i) == "sm:" ? Open(Service::kManager) : Connection{kPortNotFound};
        }
    }
    return {kOutOfRange};
}

bool Ipc::CloseHandle(std::uint32_t handle) {
    if (auto* session = Find(handle)) {
        *session = {};
        return true;
    }
    return false;
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchControl(const Session& session, const IpcRequest& request) {
    if (request.command == kQueryPointerBufferSize) {
        if (request.sends_pid || !request.payload.empty()) {
            return std::unexpected(kInvalidArgument);
        }
        return IpcReply{.payload_words = 1};
    }
    if (session.service != Service::kSettings) {
        return IpcReply{.result = kUnknownCommand};
    }
    switch (request.command) {
        case kConvertCurrentObjectToDomain:
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            if (session.domain_root) {
                return IpcReply{.result = kPreconditionViolation};
            }
            if (next_domain_id_ == 0) {
                return IpcReply{.result = kOutOfDomains};
            }
            return IpcReply{.payload = {next_domain_id_}, .payload_words = 1, .domain_root = next_domain_id_};
        case kCopyFromCurrentDomain: {
            if (request.sends_pid || request.payload.size() != 1) {
                return std::unexpected(kInvalidArgument);
            }
            if (!session.domain_root) {
                return IpcReply{.result = kTargetNotDomain};
            }
            if (request.payload[0] == 0 || request.payload[0] != *session.domain_root) {
                return IpcReply{.result = kDomainObjectNotFound};
            }
            const auto copy = Open(session.service);
            return IpcReply{.result = copy.result, .move_handle = copy.handle};
        }
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::Dispatch(const Session& session, const IpcRequest& request) {
    if (request.type == IpcRequestType::kControl) {
        return DispatchControl(session, request);
    }
    if (request.domain_object) {
        if (request.domain_object != session.domain_root) {
            return IpcReply{.result = kTargetNotFound};
        }
        if (request.type == IpcRequestType::kCloseObject) {
            return IpcReply{.domain_root = 0};
        }
    }
    if (session.service == Service::kSettings) {
        if (request.command != 0) {  // GetLanguageCode
            return IpcReply{.result = kUnknownCommand};
        }
        if (request.sends_pid || !request.payload.empty()) {
            return std::unexpected(kInvalidArgument);
        }
        return IpcReply{.payload = language_code_, .payload_words = language_code_.size()};
    }
    switch (request.command) {
        case 0:  // RegisterClient
        case 4: {  // DetachClient
            // CMIF carries an extra u64 PID placeholder in the inline arguments.
            const std::size_t payload_words = request.protocol == IpcProtocol::kCmif ? 2 : 0;
            if (request.payload.size() != payload_words) {
                return std::unexpected(kInvalidArgument);
            }
            // The session already belongs to this process. Only the PID descriptor
            // matters here. The caller's placeholder PID is never used as identity.
            return request.sends_pid ? IpcReply{.registration = request.command == 0}
                                     : IpcReply{.result = kInvalidClient};
        }
        case 1: {  // GetServiceHandle
            if (request.sends_pid || request.payload.size() != 2) {
                return std::unexpected(kInvalidArgument);
            }
            if (!session.registered) {
                return IpcReply{.result = kInvalidClient};
            }
            if (request.payload[0] == 0 && request.payload[1] == 0) {
                return IpcReply{.result = kInvalidServiceName};
            }
            constexpr std::uint32_t kSettingsName = 0x00746573;  // "set" and zero padding.
            if (request.payload[0] != kSettingsName || request.payload[1] != 0) {
                return IpcReply{.result = kServiceNotRegistered};
            }
            const auto settings = Open(Service::kSettings);
            return IpcReply{.result = settings.result, .move_handle = settings.handle};
        }
        default:
            return IpcReply{.result = request.protocol == IpcProtocol::kTipc ? kTipcInvalidMethod : kUnknownCommand};
    }
}

std::uint32_t Ipc::SendSyncRequest(GuestMemory& memory, std::uint32_t handle, std::uint64_t address) {
    auto* session = Find(handle);
    if (!session) {
        return kResultInvalidHandle;
    }
    if (session->closed) {
        return kSessionClosed;
    }
    CommandBuffer buffer;
    if (!memory.CanAccess(address, sizeof(buffer), GuestAccess::kWrite) ||
        !memory.Read(address, std::as_writable_bytes(std::span(buffer)))) {
        return kResultInvalidPointer;
    }
    const auto request = ParseRequest(buffer, session->domain_root.has_value());
    if (!request) {
        return request.error();
    }
    if (request->protocol == IpcProtocol::kTipc && session->service != Service::kManager) {
        return kUnsupported;
    }
    if (request->type == IpcRequestType::kClose) {
        session->closed = true;
        return kSessionClosed;
    }
    const auto reply = Dispatch(*session, *request);
    if (!reply) {
        return reply.error();
    }
    if (!WriteReply(memory, address, *request, *reply)) {
        if (reply->move_handle != 0) {
            (void)CloseHandle(reply->move_handle);
        }
        return kResultInvalidPointer;
    }
    session->registered = reply->registration.value_or(session->registered);
    if (reply->domain_root) {
        if (!session->domain_root) {
            ++next_domain_id_;
        }
        session->domain_root = reply->domain_root;
    }
    return 0;
}

}  // namespace biwa::runtime
