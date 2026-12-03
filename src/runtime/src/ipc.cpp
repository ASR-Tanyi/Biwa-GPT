// SPDX-License-Identifier: GPL-3.0-or-later

#include "ipc.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "biwa/runtime/boot.h"
#include "biwa/runtime/memory.h"
#include "horizon_result.h"

namespace biwa::runtime {

enum class IpcProtocol { kCmif, kTipc };
enum class IpcRequestType { kClose, kRequest, kControl, kCloseObject };

struct MapAliasBuffer {
    std::uint64_t address;
    std::uint64_t size;
    std::uint32_t mode;
};

struct PointerBuffer {
    std::uint64_t address;
    std::uint16_t size;
    std::uint8_t index;
};

struct IpcRequest {
    IpcProtocol protocol;
    IpcRequestType type;
    std::uint32_t command = 0;
    bool sends_pid = false;
    std::span<const std::uint32_t> payload{};
    std::optional<std::uint32_t> domain_object{};
    std::optional<MapAliasBuffer> receive_buffer{};
    std::span<const std::uint32_t> send_pointer_words{};
    std::span<const std::uint32_t> send_alias_words{};
};

struct NewDomainObject {
    std::size_t slot;
    std::uint32_t id;
    IpcService service;
};

struct IpcReply {
    std::uint32_t result = 0;
    std::uint32_t move_handle = 0;
    std::array<std::uint32_t, 2> payload{};
    std::size_t payload_words = 0;
    std::optional<bool> registration{};
    std::optional<NewDomainObject> new_object{};
    std::span<const std::byte> output{};
};

namespace {

constexpr auto kInvalidArgument = KernelResult(14);
constexpr auto kOutOfHandles = KernelResult(105);
constexpr auto kInvalidCurrentMemory = KernelResult(106);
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
constexpr auto kInvalidLanguage = HorizonResult(105, 625);
constexpr auto kFsTargetNotFound = HorizonResult(2, 1002);
constexpr auto kFsOutOfRange = HorizonResult(2, 3005);
constexpr auto kFsReadFailure = HorizonResult(2, 5305);
constexpr auto kFsInvalidOffset = HorizonResult(2, 6061);
constexpr auto kFsInvalidSize = HorizonResult(2, 6062);
constexpr auto kFsNotInitialized = HorizonResult(2, 6902);

constexpr std::uint16_t kCmifClose = 2;
constexpr std::uint16_t kCmifRequest = 4;
constexpr std::uint16_t kCmifControl = 5;
constexpr std::uint16_t kTipcClose = 0xf;
constexpr std::uint16_t kTipcCommandBase = 0x10;
constexpr std::uint32_t kHasSpecialHeader = 1u << 31;
constexpr std::uint32_t kRawWordCountMask = 0x3ff;
constexpr std::uint32_t kSendPointerCountMask = 0xfu << 16;
constexpr std::uint32_t kSendAliasCountMask = 0xfu << 20;
constexpr std::uint32_t kReceiveCountMask = 0xfu << 24;
constexpr std::uint32_t kSendPid = 1;
constexpr std::uint32_t kMoveOneHandle = 1u << 5;
constexpr std::uint32_t kCmifInMagic = 0x49434653;   // SFCI
constexpr std::uint32_t kCmifOutMagic = 0x4f434653;  // SFCO
constexpr std::size_t kHipcHeaderWords = 2;
constexpr std::size_t kMapAliasWords = 3;
constexpr std::size_t kPointerWords = 2;
constexpr std::size_t kCmifHeaderWords = 4;
constexpr std::size_t kCmifPaddingWords = 4;
constexpr std::size_t kDomainHeaderWords = 4;
constexpr std::uint32_t kDomainSendMessage = 1;
constexpr std::uint32_t kDomainCloseObject = 2;
constexpr std::uint32_t kConvertCurrentObjectToDomain = 0;
constexpr std::uint32_t kCopyFromCurrentDomain = 1;
constexpr std::uint32_t kQueryPointerBufferSize = 3;
constexpr std::uint32_t kGetLanguageCode = 0;
constexpr std::uint32_t kMakeLanguageCode = 2;
constexpr std::uint32_t kGetAvailableLanguageCodes2 = 5;
constexpr std::uint32_t kGetAvailableLanguageCodeCount2 = 6;
constexpr std::uint32_t kSetCurrentProcess = 1;
constexpr std::uint32_t kOpenFileSystem = 0;
constexpr std::uint32_t kOpenFileSystemWithId = 8;
constexpr std::uint32_t kOpenFileSystemWithAttributes = 10;
constexpr std::uint32_t kOpenDataStorageByCurrentProcess = 200;
constexpr std::uint32_t kStorageRead = 0;
constexpr std::uint32_t kStorageGetSize = 4;
constexpr std::uint32_t kMapAliasNormal = 0;
constexpr std::uint32_t kMapAliasNonSecure = 1;
constexpr std::uint32_t kMapAliasInvalid = 2;
constexpr std::size_t kFsPathSize = 0x301;

// LanguageCode entries are zero-padded eight-byte strings in Horizon Language order.
constexpr char kLanguageCodes[][8] = {
    "ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW",
    "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR",
};

// The first 0x100 bytes of the TLR contain the HIPC command buffer.
using CommandBuffer = std::array<std::uint32_t, 0x100 / sizeof(std::uint32_t)>;

MapAliasBuffer DecodeMapAlias(std::span<const std::uint32_t, kMapAliasWords> words) {
    const auto upper = words[2];
    return {.address = words[1] | (std::uint64_t{upper >> 28} << 32) | (std::uint64_t{(upper >> 2) & 0x3fffff} << 36),
            .size = words[0] | (std::uint64_t{(upper >> 24) & 0xf} << 32), .mode = upper & 3};
}

PointerBuffer DecodePointer(std::span<const std::uint32_t, kPointerWords> words) {
    const auto header = words[0];
    return {.address = words[1] | (std::uint64_t{(header >> 12) & 0xf} << 32) |
                       (std::uint64_t{(header >> 6) & 0x3f} << 36),
            .size = static_cast<std::uint16_t>(header >> 16), .index = static_cast<std::uint8_t>(header & 0x3f)};
}

std::expected<IpcRequest, std::uint32_t> ParseRequest(const CommandBuffer& buffer, bool is_domain) {
    const auto tag = static_cast<std::uint16_t>(buffer[0]);
    const auto flags = buffer[1];
    const auto receive_count = (buffer[0] & kReceiveCountMask) >> 24;
    const auto pointer_count = (buffer[0] & kSendPointerCountMask) >> 16;
    const auto alias_count = (buffer[0] & kSendAliasCountMask) >> 20;
    if ((buffer[0] & ~(0xffffu | kSendPointerCountMask | kSendAliasCountMask | kReceiveCountMask)) != 0 ||
        (flags & ~(kHasSpecialHeader | kRawWordCountMask)) != 0 ||
        receive_count > 1 || ((receive_count || pointer_count || alias_count) && tag != kCmifRequest)) {
        return std::unexpected(kUnsupported);
    }
    const bool sends_pid = (flags & kHasSpecialHeader) != 0;
    if (sends_pid && buffer[kHipcHeaderWords] != kSendPid) {
        return std::unexpected(kUnsupported);  // The only supported input descriptor is a PID.
    }
    const std::size_t raw_words = flags & kRawWordCountMask;
    const std::size_t pointer_start = kHipcHeaderWords + (sends_pid ? 3 : 0);
    const auto alias_start = pointer_start + pointer_count * kPointerWords;
    const auto receive_start = alias_start + alias_count * kMapAliasWords;
    const auto raw_start = receive_start + receive_count * kMapAliasWords;
    if (raw_start > buffer.size() || raw_words > buffer.size() - raw_start) {
        return std::unexpected(kInvalidArgument);
    }
    const auto pointers = std::span(buffer).subspan(pointer_start, alias_start - pointer_start);
    const auto aliases = std::span(buffer).subspan(alias_start, receive_start - alias_start);
    std::optional<MapAliasBuffer> receive_buffer;
    if (receive_count != 0) {
        const auto descriptor = DecodeMapAlias(std::span(buffer).subspan(receive_start).first<kMapAliasWords>());
        if (descriptor.mode != kMapAliasNormal && descriptor.mode != kMapAliasNonSecure) {
            return std::unexpected(kUnsupported);
        }
        receive_buffer = descriptor;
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
        if (operation == kDomainCloseObject && !sends_pid && !receive_buffer && pointers.empty() && aliases.empty() &&
            cmif.empty()) {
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
        .receive_buffer = receive_buffer, .send_pointer_words = pointers, .send_alias_words = aliases,
    };
}

std::uint32_t CheckSendBuffers(const GuestMemory& memory, const IpcRequest& request) {
    const auto readable = [&](std::uint64_t address, std::uint64_t size) {
        return size == 0 || (size <= std::numeric_limits<std::size_t>::max() &&
                            memory.CanAccess(address, static_cast<std::size_t>(size), GuestAccess::kRead));
    };
    for (auto words = request.send_pointer_words; !words.empty(); words = words.subspan(kPointerWords)) {
        const auto buffer = DecodePointer(words.first<kPointerWords>());
        if (!readable(buffer.address, buffer.size)) {
            return kInvalidCurrentMemory;
        }
    }
    for (auto words = request.send_alias_words; !words.empty(); words = words.subspan(kMapAliasWords)) {
        const auto buffer = DecodeMapAlias(words.first<kMapAliasWords>());
        if (buffer.mode == kMapAliasInvalid) {
            return kUnsupported;
        }
        if (!readable(buffer.address, buffer.size)) {
            return kInvalidCurrentMemory;
        }
    }
    return 0;
}

bool IsContentPathCommand(std::uint32_t command) {
    return command == kOpenFileSystem || command == kOpenFileSystemWithId || command == kOpenFileSystemWithAttributes;
}

bool WriteReply(GuestMemory& memory, std::uint64_t address, const IpcRequest& request, const IpcReply& reply) {
    CommandBuffer buffer{};
    const bool returns_object = request.domain_object && reply.new_object;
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
        const std::size_t aligned_start = (raw_start + 3) & ~std::size_t{3};
        const std::size_t cmif_start = aligned_start + (request.domain_object ? kDomainHeaderWords : 0);
        if (returns_object) {
            buffer[aligned_start] = 1;
        }
        buffer[cmif_start] = kCmifOutMagic;
        buffer[cmif_start + 2] = reply.result;
        payload_start = cmif_start + kCmifHeaderWords;
    }
    std::ranges::copy(std::span(reply.payload).first(reply.payload_words), buffer.begin() + payload_start);
    std::size_t end = payload_start + reply.payload_words;
    if (returns_object) {
        buffer[end++] = reply.new_object->id;
    }
    buffer[1] |= static_cast<std::uint32_t>(end - raw_start);
    const auto output = reply.output;
    // Both mappings have been checked, and neither changes during a synchronous call.
    if (!output.empty() &&
        (!request.receive_buffer || output.size() > request.receive_buffer->size ||
         !memory.Write(request.receive_buffer->address, output))) {
        return false;
    }
    return memory.Write(address, std::as_bytes(std::span(buffer).first(end)));
}

}  // namespace

Ipc::Ipc(std::uint32_t bootstrap_thread_handle, std::array<char, 8> language_code, nx::StoragePtr romfs)
    : language_code_(std::bit_cast<decltype(language_code_)>(language_code)),
      romfs_(std::move(romfs)),
      bootstrap_thread_handle_(bootstrap_thread_handle) {}

Ipc::Session* Ipc::Find(std::uint32_t handle) {
    const auto session = std::ranges::find(sessions_, handle, &Session::handle);
    return handle != 0 && session != sessions_.end() ? &*session : nullptr;
}

Ipc::Connection Ipc::Open(IpcService service, bool registered) {
    const auto free = std::ranges::find(sessions_, 0u, &Session::handle);
    if (next_handle_ == bootstrap_thread_handle_) {
        ++next_handle_;
    }
    if (free == sessions_.end() || next_handle_ >= kCurrentThreadHandle) {
        return {kOutOfHandles};
    }
    *free = Session{.handle = next_handle_++, .service = service, .registered = registered};
    return {0, free->handle};
}

Ipc::Connection Ipc::ConnectToNamedPort(const GuestMemory& memory, std::uint64_t name_address) {
    std::array<char, 12> name{};
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (!memory.Read(name_address + i, std::as_writable_bytes(std::span(&name[i], 1)))) {
            return {kResultInvalidPointer};
        }
        if (name[i] == '\0') {
            return std::string_view(name.data(), i) == "sm:" ? Open(IpcService::kManager) : Connection{kPortNotFound};
        }
    }
    return {kOutOfRange};
}

bool Ipc::CloseHandle(std::uint32_t handle) {
    if (auto* session = Find(handle)) {
        if (session->domain) {
            CloseDomainObjects(handle);
        }
        *session = {};
        return true;
    }
    return false;
}

Ipc::DomainObject* Ipc::FindDomainObject(std::uint32_t owner, std::uint32_t id) {
    const auto found = std::ranges::find(objects_, id, &DomainObject::id);
    return id != 0 && found != objects_.end() && found->owner == owner ? &*found : nullptr;
}

IpcReply Ipc::StageDomainObject(IpcService service) const {
    const auto free = std::ranges::find(objects_, 0u, &DomainObject::id);
    if (free == objects_.end() || next_domain_id_ == 0) {
        return IpcReply{.result = kOutOfDomains};
    }
    return IpcReply{.new_object = NewDomainObject{
        .slot = static_cast<std::size_t>(free - objects_.begin()), .id = next_domain_id_, .service = service,
    }};
}

void Ipc::CloseDomainObjects(std::uint32_t owner) {
    for (auto& object : objects_) {
        if (object.owner == owner) {
            object = {};
        }
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchControl(const Session& session, const IpcRequest& request) {
    if (request.command == kQueryPointerBufferSize) {
        if (request.sends_pid || !request.payload.empty()) {
            return std::unexpected(kInvalidArgument);
        }
        return IpcReply{.payload_words = 1};
    }
    if (session.service == IpcService::kManager) {
        return IpcReply{.result = kUnknownCommand};
    }
    switch (request.command) {
        case kConvertCurrentObjectToDomain: {
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            if (session.domain) {
                return IpcReply{.result = kPreconditionViolation};
            }
            auto reply = StageDomainObject(session.service);
            if (reply.new_object) {
                reply.payload[0] = reply.new_object->id;
                reply.payload_words = 1;
            }
            return reply;
        }
        case kCopyFromCurrentDomain: {
            if (request.sends_pid || request.payload.size() != 1) {
                return std::unexpected(kInvalidArgument);
            }
            if (!session.domain) {
                return IpcReply{.result = kTargetNotDomain};
            }
            const auto* object = FindDomainObject(session.handle, request.payload[0]);
            if (!object) {
                return IpcReply{.result = kDomainObjectNotFound};
            }
            const auto copy = Open(object->service, object->service == IpcService::kFilesystem && session.registered);
            return IpcReply{.result = copy.result, .move_handle = copy.handle};
        }
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchSettings(const IpcRequest& request) const {
    const auto codes = std::span(kLanguageCodes);
    const auto valid_input = [&](std::size_t words) { return !request.sends_pid && request.payload.size() == words; };
    switch (request.command) {
        case kGetLanguageCode:
            if (!valid_input(0)) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{.payload = language_code_, .payload_words = language_code_.size()};
        case kMakeLanguageCode: {
            if (!valid_input(1)) {
                return std::unexpected(kInvalidArgument);
            }
            const auto index = request.payload[0];
            if (index >= codes.size()) {
                return IpcReply{.result = kInvalidLanguage};
            }
            return IpcReply{.payload = std::bit_cast<decltype(language_code_)>(codes[index]), .payload_words = 2};
        }
        case kGetAvailableLanguageCodes2: {
            if (!valid_input(0) || !request.receive_buffer) {
                return std::unexpected(kInvalidArgument);
            }
            const auto count = static_cast<std::size_t>(
                std::min<std::uint64_t>(request.receive_buffer->size / sizeof(kLanguageCodes[0]), codes.size()));
            return IpcReply{
                .payload = {static_cast<std::uint32_t>(count)}, .payload_words = 1,
                .output = std::as_bytes(codes.first(count)),
            };
        }
        case kGetAvailableLanguageCodeCount2:
            if (!valid_input(0)) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{.payload = {static_cast<std::uint32_t>(codes.size())}, .payload_words = 1};
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchFilesystem(const Session& session, const IpcRequest& request,
                                                           const GuestMemory& memory) {
    switch (request.command) {
        case kOpenFileSystem:
        case kOpenFileSystemWithId:
        case kOpenFileSystemWithAttributes: {
            const auto expected_words = request.command == kOpenFileSystem ? 1u : 4u;
            if (request.sends_pid || request.payload.size() != expected_words ||
                request.send_pointer_words.size() != kPointerWords || !request.send_alias_words.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            const auto source = DecodePointer(request.send_pointer_words.first<kPointerWords>());
            std::array<char, kFsPathSize> path;
            if (source.index != 0 || source.size != path.size() ||
                !memory.Read(source.address, std::as_writable_bytes(std::span(path))) ||
                std::ranges::find(path, '\0') == path.end()) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{.result = session.registered ? kFsTargetNotFound : kFsNotInitialized};
        }
        case kSetCurrentProcess:
            if (!request.sends_pid || request.payload.size() != 2) {
                return std::unexpected(kInvalidArgument);
            }
            // This session belongs to the boot process. The inline PID is a placeholder.
            return IpcReply{.registration = true};
        case kOpenDataStorageByCurrentProcess: {
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            if (!session.registered) {
                return IpcReply{.result = kFsNotInitialized};
            }
            if (!romfs_) {
                return IpcReply{.result = kFsTargetNotFound};
            }
            if (request.domain_object) {
                return StageDomainObject(IpcService::kStorage);
            }
            const auto storage = Open(IpcService::kStorage);
            return IpcReply{.result = storage.result, .move_handle = storage.handle};
        }
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchStorage(const IpcRequest& request, GuestMemory& memory) const {
    switch (request.command) {
        case kStorageGetSize: {
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            const auto size = romfs_->Size();
            return IpcReply{
                .payload = {static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size >> 32)},
                .payload_words = 2,
            };
        }
        case kStorageRead: {
            if (request.sends_pid || !request.receive_buffer || request.payload.size() != 4) {
                return std::unexpected(kInvalidArgument);
            }
            const auto offset = request.payload[0] | (std::uint64_t{request.payload[1]} << 32);
            const auto size = request.payload[2] | (std::uint64_t{request.payload[3]} << 32);
            if (offset > INT64_MAX) {
                return IpcReply{.result = kFsInvalidOffset};
            }
            if (size > request.receive_buffer->size) {
                return IpcReply{.result = kFsInvalidSize};
            }
            if (!nx::RangeFits(offset, size, romfs_->Size())) {
                return IpcReply{.result = kFsOutOfRange};
            }
            // Dispatch checked the complete destination. Stream from the pinned local file with
            // bounded scratch space, committing each chunk after its read completes.
            std::array<std::byte, 64 * 1024> data;
            for (std::uint64_t copied = 0; copied < size;) {
                const auto bytes = std::span(data).first(std::min<std::uint64_t>(data.size(), size - copied));
                if (!romfs_->Read(offset + copied, bytes)) {
                    return IpcReply{.result = kFsReadFailure};
                }
                if (!memory.Write(request.receive_buffer->address + copied, bytes)) {
                    return std::unexpected(kInvalidCurrentMemory);
                }
                copied += bytes.size();
            }
            return IpcReply{};
        }
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchTime(IpcService service, const IpcRequest& request) {
    // The headless runtime opens the five standard interfaces and supplies the system clocks.
    constexpr std::array services{IpcService::kSystemClock, IpcService::kSystemClock, IpcService::kSteadyClock,
                                  IpcService::kTimeZone, IpcService::kSystemClock};
    const bool open = service == IpcService::kTime && request.command < services.size();
    const bool get_time = service == IpcService::kSystemClock && request.command == 0;
    if (!open && !get_time) {
        return IpcReply{.result = kUnknownCommand};
    }
    if (request.sends_pid || !request.payload.empty()) {
        return std::unexpected(kInvalidArgument);
    }
    if (open) {
        const auto session = Open(services[request.command]);
        return IpcReply{.result = session.result, .move_handle = session.handle};
    }
    using namespace std::chrono;
    const auto now = static_cast<std::uint64_t>(floor<seconds>(system_clock::now()).time_since_epoch().count());
    return IpcReply{.payload = {static_cast<std::uint32_t>(now), static_cast<std::uint32_t>(now >> 32)},
                    .payload_words = 2};
}

std::expected<IpcReply, std::uint32_t> Ipc::Dispatch(const Session& session, const IpcRequest& request,
                                                    GuestMemory& memory, std::uint64_t address) {
    if (request.type == IpcRequestType::kControl) {
        return DispatchControl(session, request);
    }
    auto service = session.service;
    if (request.domain_object) {
        const auto* object = FindDomainObject(session.handle, *request.domain_object);
        if (!object) {
            return IpcReply{.result = kTargetNotFound};
        }
        if (request.type == IpcRequestType::kCloseObject) {
            return IpcReply{};
        }
        service = object->service;
    }
    if (const auto result = CheckSendBuffers(memory, request); result != 0) {
        return std::unexpected(result);
    }
    if ((!request.send_pointer_words.empty() || !request.send_alias_words.empty()) &&
        (service != IpcService::kFilesystem || !IsContentPathCommand(request.command))) {
        return std::unexpected(kUnsupported);
    }
    if (const auto& output = request.receive_buffer) {
        const bool settings_receive = service == IpcService::kSettings &&
                                      request.command == kGetAvailableLanguageCodes2 &&
                                      output->mode == kMapAliasNormal;
        const bool storage_receive = service == IpcService::kStorage && request.command == kStorageRead;
        if (!settings_receive && !storage_receive) {
            return std::unexpected(kUnsupported);
        }
        if (output->size != 0 &&
            (output->size > std::numeric_limits<std::size_t>::max() ||
             !memory.CanAccess(output->address, static_cast<std::size_t>(output->size), GuestAccess::kWrite) ||
             (output->address < address + sizeof(CommandBuffer) && address < output->address + output->size))) {
            return std::unexpected(kInvalidCurrentMemory);
        }
    }
    switch (service) {
        case IpcService::kSettings:
            return DispatchSettings(request);
        case IpcService::kFilesystem:
            return DispatchFilesystem(session, request, memory);
        case IpcService::kStorage:
            return DispatchStorage(request, memory);
        case IpcService::kTime:
        case IpcService::kSystemClock:
        case IpcService::kSteadyClock:
        case IpcService::kTimeZone:
            return DispatchTime(service, request);
        case IpcService::kManager:
            break;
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
            const auto name = request.payload[0] | (std::uint64_t{request.payload[1]} << 32);
            if (name == 0) {
                return IpcReply{.result = kInvalidServiceName};
            }
            constexpr std::uint64_t kSettingsName = 0x00746573;  // "set" and zero padding.
            constexpr auto kFilesystemName = UINT64_C(0x007672732d707366);  // "fsp-srv"
            constexpr auto kTimeName = UINT64_C(0x0000753a656d6974);  // "time:u"
            Connection connection;
            switch (name) {
                case kSettingsName:
                    connection = Open(IpcService::kSettings);
                    break;
                case kFilesystemName:
                    connection = Open(IpcService::kFilesystem);
                    break;
                case kTimeName:
                    connection = Open(IpcService::kTime);
                    break;
                default:
                    return IpcReply{.result = kServiceNotRegistered};
            }
            return IpcReply{.result = connection.result, .move_handle = connection.handle};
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
    const auto request = ParseRequest(buffer, session->domain);
    if (!request) {
        return request.error();
    }
    if (request->protocol == IpcProtocol::kTipc && session->service != IpcService::kManager) {
        return kUnsupported;
    }
    if (request->type == IpcRequestType::kClose) {
        if (session->domain) {
            CloseDomainObjects(handle);
        }
        session->closed = true;
        return kSessionClosed;
    }
    const auto reply = Dispatch(*session, *request, memory, address);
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
    if (const auto& object = reply->new_object) {
        objects_[object->slot] = DomainObject{.id = object->id, .owner = handle, .service = object->service};
        ++next_domain_id_;
        session->domain = true;
    }
    if (request->type == IpcRequestType::kCloseObject && reply->result == 0) {
        *FindDomainObject(handle, *request->domain_object) = {};
    }
    return 0;
}

}  // namespace biwa::runtime
