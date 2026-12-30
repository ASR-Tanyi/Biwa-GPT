// SPDX-License-Identifier: GPL-3.0-or-later

#include "ipc.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/core/file.h"
#include "biwa/runtime/boot.h"
#include "biwa/runtime/display.h"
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

struct AppletStorage {
    explicit AppletStorage(std::size_t size) : bytes(size), writable(true) {}
    explicit AppletStorage(std::span<const std::byte> input) : bytes(input.begin(), input.end()), writable(false) {}

    std::vector<std::byte> bytes;
    bool writable;
};

struct ControllerApplet {
    // PushInData snapshots each input before the caller closes its IStorage.
    std::array<std::vector<std::byte>, 3> inputs{};
    unsigned count = 0;
    std::shared_ptr<ManualResetEvent> signal = std::make_shared<ManualResetEvent>();
    bool started = false;
    std::shared_ptr<AppletStorage> output{};
};

struct IpcRequest {
    IpcProtocol protocol;
    IpcRequestType type;
    std::uint32_t command = 0;
    bool sends_pid = false;
    std::span<const std::uint32_t> payload{};
    std::optional<std::uint32_t> domain_object{};
    std::optional<std::uint32_t> input_object{};
    std::array<MapAliasBuffer, 3> receive_buffers{};
    std::size_t receive_count = 0;
    const MapAliasBuffer* Output() const { return receive_count ? receive_buffers.data() : nullptr; }
    std::span<const std::uint32_t> send_pointer_words{};
    std::span<const std::uint32_t> send_alias_words{};
    std::span<const std::uint32_t> copied_handles{};
    std::size_t payload_bytes = 0;
};

struct NewDomainObject {
    std::size_t slot;
    std::uint32_t id;
    IpcService service;
};

struct IpcReply {
    std::uint32_t result = 0;
    std::uint32_t move_handle = 0;
    std::uint32_t copy_handle = 0;
    std::array<std::uint32_t, 8> payload{};
    std::size_t payload_words = 0;
    std::optional<bool> registration{};
    std::optional<NewDomainObject> new_object{};
    std::span<const std::byte> output{};
    SaveObject new_save{};
    std::shared_ptr<AppletStorage> storage{};
    std::shared_ptr<ControllerApplet> applet{};
    bool consume_launch_parameter = false;
};

namespace {

constexpr auto kInvalidArgument = KernelResult(14);
constexpr auto kOutOfMemory = KernelResult(104);
constexpr auto kInvalidSize = KernelResult(101);
constexpr auto kInvalidAddress = KernelResult(102);
constexpr auto kInvalidPermission = KernelResult(108);
constexpr auto kOutOfHandles = KernelResult(105);
constexpr auto kInvalidCurrentMemory = KernelResult(106);
constexpr auto kOutOfRange = KernelResult(119);
constexpr auto kPortNotFound = KernelResult(121);
constexpr auto kSessionClosed = KernelResult(123);
constexpr auto kInvalidState = KernelResult(125);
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
constexpr std::uint16_t kCmifRequestWithContext = 6;
constexpr std::uint16_t kCmifControlWithContext = 7;
constexpr std::uint16_t kTipcClose = 0xf;
constexpr std::uint16_t kTipcCommandBase = 0x10;
constexpr std::uint32_t kHasSpecialHeader = 1u << 31;
constexpr std::uint32_t kRawWordCountMask = 0x3ff;
constexpr std::uint32_t kReceiveStaticModeMask = 0xfu << 10;
constexpr std::uint32_t kOneReceiveStatic = 3u << 10;
constexpr std::uint32_t kTwoReceiveStatics = 4u << 10;
constexpr std::uint32_t kSendPointerCountMask = 0xfu << 16;
constexpr std::uint32_t kSendAliasCountMask = 0xfu << 20;
constexpr std::uint32_t kReceiveCountMask = 0xfu << 24;
constexpr std::uint32_t kExchangeCountMask = 0xfu << 28;
constexpr std::uint32_t kSendPid = 1;
constexpr std::uint32_t kCopyHandleMask = 0xfu << 1;
constexpr std::uint32_t kMoveHandleMask = 0xfu << 5;
constexpr std::uint32_t kCopyOneHandle = 1u << 1;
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
constexpr std::uint32_t kCloneCurrentObject = 2;
constexpr std::uint32_t kQueryPointerBufferSize = 3;
constexpr std::uint32_t kHidPointerBufferSize = 0x100;
constexpr std::uint32_t kListAudioDeviceNames = 6;
constexpr std::uint32_t kSetAudioDeviceVolume = 7;
constexpr std::uint32_t kGetAudioDeviceVolume = 8;
constexpr std::uint32_t kSetSupportedNpadIds = 102;
constexpr std::uint32_t kSendVibrationValues = 206;
constexpr std::size_t kNpadHoldOffset = 0x3e208;  // Hold orientation within HID's NpadCondition.
constexpr std::size_t kNpadPlayerOneOffset = 0x9a00;
constexpr std::size_t kNpadHandheldOffset = kNpadPlayerOneOffset + 8 * 0x5000;
constexpr std::uint32_t kNpadFullKey = 1u << 0;
constexpr std::uint32_t kNpadHandheld = 1u << 1;
constexpr std::uint32_t kNpadHandheldId = 0x20;
constexpr std::uint32_t kNpadHandheldIdBit = 1u << 8;
constexpr std::size_t kNpadFullKeyLifo = 0x28;
constexpr std::size_t kNpadHandheldLifo = 0x378;
constexpr std::size_t kNpadSystemExtLifo = 0x1408;
constexpr std::size_t kNpadPublishedSize = 0x41a8;
struct NpadHoldState {
    std::uint32_t orientation;
    std::uint8_t valid = 1;
    std::array<std::byte, 3> reserved{};
};
static_assert(sizeof(NpadHoldState) == 8 && offsetof(NpadHoldState, valid) == 4);

void AppendNpad(NpadLifo& lifo, std::uint32_t style, std::uint64_t number, std::uint64_t ticks,
                const BiwaPadState& pad) {
    constexpr auto connected = 1u, rails = (1u << 2) | (1u << 4);
    if (lifo.count) lifo.tail = (lifo.tail + 1) % lifo.capacity;
    lifo.timestamp = ticks;
    lifo.count = std::min(lifo.count + 1, lifo.capacity);
    // The SDK retries reads while the guard is odd. PublishShared copies the
    // completed record under the memory lock, so expose the even sequence only.
    const auto guard = number << 1;
    lifo.records[lifo.tail] = {guard, number, pad, style == kNpadHandheld ? connected | rails : connected, 0};
}

void WriteNpad(std::span<std::byte> entry, std::uint32_t style, const NpadLifo& lifo) {
    const bool handheld = style == kNpadHandheld;
    const std::uint32_t device = handheld ? (1u << 2) | (1u << 3) : 1u;
    constexpr std::uint64_t properties = (1u << 3) | (1u << 11) | (1u << 13) | (1u << 14) | (1u << 15);
    const std::array<std::uint32_t, 3> battery{4, handheld ? 4u : 0u, handheld ? 4u : 0u};
    std::memcpy(entry.data(), &style, sizeof(style));
    std::memcpy(entry.data() + (handheld ? kNpadHandheldLifo : kNpadFullKeyLifo), &lifo, sizeof(lifo));
    std::memcpy(entry.data() + kNpadSystemExtLifo, &lifo, sizeof(lifo));
    std::memcpy(entry.data() + 0x4188, &device, sizeof(device));
    std::memcpy(entry.data() + 0x4190, &properties, sizeof(properties));
    std::memcpy(entry.data() + 0x419c, battery.data(), sizeof(battery));
}

std::size_t NpadOffset(std::uint32_t style) {
    return style == kNpadHandheld ? kNpadHandheldOffset : kNpadPlayerOneOffset;
}
constexpr std::uint32_t kGetLanguageCode = 0;
constexpr std::uint32_t kMakeLanguageCode = 2;
constexpr std::uint32_t kGetAvailableLanguageCodes2 = 5;
constexpr std::uint32_t kGetAvailableLanguageCodeCount2 = 6;
constexpr std::uint32_t kSetCurrentProcess = 1;
constexpr std::uint32_t kOpenFileSystem = 0;
constexpr std::uint32_t kOpenFileSystemWithId = 8;
constexpr std::uint32_t kOpenFileSystemWithAttributes = 10;
constexpr std::uint32_t kOpenSaveDataFileSystem = 51;
constexpr std::uint32_t kOpenDataStorageByCurrentProcess = 200;
constexpr std::uint32_t kGetGlobalAccessLogMode = 1005;
constexpr std::uint32_t kStorageRead = 0;
constexpr std::uint32_t kStorageGetSize = 4;
constexpr std::uint32_t kMapAliasNormal = 0;
constexpr std::uint32_t kMapAliasNonSecure = 1;
constexpr std::uint32_t kMapAliasInvalid = 2;
constexpr std::size_t kFsPathSize = 0x301;
// Allow the SDK to marshal both fixed-size paths of a filesystem rename.
constexpr std::uint32_t kFsPointerBufferSize = 0x800;
constexpr std::uint32_t kDefaultDisplayId = 1;
constexpr std::uint32_t kManagedLayerId = 1;
constexpr std::uint32_t kRecordingLayerId = 2;
constexpr std::array<std::uint64_t, 2> kLocalUserId{1, 0};
struct PreselectedUserParameter {
    std::uint32_t magic = 0xc79497ca;
    std::uint32_t selected = 1;
    std::array<std::uint64_t, 2> uid = kLocalUserId;
    std::array<std::byte, 0x70> reserved{};
};
static_assert(sizeof(PreselectedUserParameter) == 0x88);
constexpr PreselectedUserParameter kPreselectedUser;
constexpr std::uint32_t kBinderQueueBuffer = 7;
constexpr std::uint32_t kBinderConnect = 10;
constexpr std::uint32_t kBinderDisconnect = 11;
constexpr std::uint32_t kNativeWindowCpuApi = 2;
constexpr std::uint32_t kFocusStateChanged = 15;

// LanguageCode entries are zero-padded eight-byte strings in Horizon Language order.
constexpr char kLanguageCodes[][8] = {
    "ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW",
    "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR",
};

// The first 0x100 bytes of the TLR contain the HIPC command buffer.
using CommandBuffer = std::array<std::uint32_t, 0x100 / sizeof(std::uint32_t)>;

std::string_view ServiceName(IpcService service) {
    constexpr std::string_view names[]{
        "sm:", "set", "fsp-srv", "fsp-srv/IStorage", "time:u", "time:u/ISystemClock", "time:u/ISteadyClock",
        "time:u/ITimeZoneService", "apm", "apm/ISession", "appletOE", "appletOE/IApplicationProxy",
        "appletOE/IApplicationFunctions", "appletOE/ILibraryAppletCreator", "appletOE/ICommonStateGetter",
        "appletOE/ISelfController", "appletOE/IWindowController", "appletOE/IAudioController",
        "appletOE/IDisplayController", "appletOE/IDebugFunctions", "KReadableEvent", "KAppletMessageEvent",
        "KLibraryAppletLaunchableEvent", "appletOE/ILibraryAppletAccessor", "KManualResetEvent",
        "hid", "hid/IAppletResource", "KSharedMemory", "hid/IActiveVibrationDeviceList",
        "vi:u", "vi:u/IApplicationDisplayService", "vi:u/IHOSBinderDriver",
        "lm", "lm/ILogger", "aoc:u", "ectx:aw", "pctl", "pctl/IParentalControlService", "time:u/KSharedMemory",
        "acc:u0", "appletOE/IStorage", "appletOE/IStorageAccessor", "acc:u0/IManagerForApplication",
        "vi:m", "vi:m/IApplicationDisplayService", "vi:s", "vi:s/IApplicationDisplayService",
        "vi:m/IManagerDisplayService", "vi/ISystemDisplayService",
        "vi/KDisplayVsyncEvent",
        "pl:u", "pl:u/KSharedMemory",
        "audren:u", "audren:u/IAudioRenderer", "audren:u/KReadableEvent", "KTransferMemory", "audren:u/IAudioDevice",
        "fsp-srv/IFileSystem", "fsp-srv/IFile", "fsp-srv/IDirectory", "mm:u",
        "audout:u", "audout:u/IAudioOut", "audout:u/KReadableEvent", "prepo:u",
    };
    static_assert(std::size(names) == static_cast<std::size_t>(IpcService::kPlayReport) + 1);
    return names[static_cast<std::size_t>(service)];
}

bool IsSharedMemory(IpcService service) {
    return service == IpcService::kHidSharedMemory || service == IpcService::kTimeSharedMemory ||
           service == IpcService::kFontSharedMemory;
}

bool IsNpadId(std::uint32_t id) { return id <= 7 || id == 0x10 || id == 0x20; }

// Vibration handles encode a style index, Npad ID and left/right actuator.
// The SDK can prepare handles before a particular pad is connected.
bool IsVibrationHandle(std::uint32_t handle) {
    const auto style = handle & 0xff;
    const auto id = (handle >> 8) & 0xff;
    return (handle >> 16) <= 1 && ((style == 3 && id <= 7) || (style == 4 && id == kNpadHandheldId));
}

bool IsViApplication(IpcService service) {
    return service == IpcService::kViApplication || service == IpcService::kViManagerApplication ||
           service == IpcService::kViSystemApplication;
}

constexpr std::array<std::uint32_t, 15> NativeWindowParcel(std::uint32_t producer_id) {
    return {0x28, 0x10, 4, 0x38, 2, 0, producer_id, 0, 0, 0, 0x70736964, 0x00767264, 0, 0, 0};
}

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

// CMIF begins on a 16-byte boundary and divides its padding around the message.
std::span<const std::uint32_t> CmifData(const CommandBuffer& buffer, std::size_t start, std::size_t words) {
    if (start > buffer.size() || words > buffer.size() - start || words < kCmifPaddingWords) {
        return {};
    }
    return std::span(buffer).subspan((start + 3) & ~std::size_t{3}, words - kCmifPaddingWords);
}

bool IsCmifRequest(std::uint16_t tag) { return tag == kCmifRequest || tag == kCmifRequestWithContext; }
bool IsCmifControl(std::uint16_t tag) { return tag == kCmifControl || tag == kCmifControlWithContext; }

void ObserveRequest(IpcCall& call, std::uint16_t tag, bool is_domain, std::span<const std::uint32_t> cmif) {
    call.tag = tag;
    call.protocol = tag >= kTipcClose ? "tipc" : "cmif";
    call.control = IsCmifControl(tag);
    if (tag == kTipcClose || tag == kCmifClose) {
        call.message = "close";
        return;
    }
    call.message = call.control ? "control" : "request";
    if (tag >= kTipcCommandBase) {
        call.command = tag - kTipcCommandBase;
        return;
    }
    const bool request = IsCmifRequest(tag);
    if (!request && !call.control) {
        return;
    }
    if (is_domain && request) {
        if (cmif.size() < kDomainHeaderWords || cmif[1] == 0) {
            return;
        }
        call.domain_object = cmif[1];
        const auto operation = cmif[0] & 0xff;
        if (operation == kDomainCloseObject) {
            call.message = "close_object";
        }
        if (operation != kDomainSendMessage || (cmif[0] >> 16) < kCmifHeaderWords * sizeof(std::uint32_t)) {
            return;
        }
        cmif = cmif.subspan(kDomainHeaderWords);
    }
    if (cmif.size() >= kCmifHeaderWords && cmif[0] == kCmifInMagic) {
        call.command = cmif[2];
    }
}

std::expected<IpcRequest, std::uint32_t> ParseRequest(const CommandBuffer& buffer, bool is_domain, IpcCall* call) {
    const auto tag = static_cast<std::uint16_t>(buffer[0]);
    const bool is_request = IsCmifRequest(tag);
    const auto flags = buffer[1];
    const auto receive_static_mode = flags & kReceiveStaticModeMask;
    const auto receive_count = (buffer[0] & kReceiveCountMask) >> 24;
    const auto pointer_count = (buffer[0] & kSendPointerCountMask) >> 16;
    const auto alias_count = (buffer[0] & kSendAliasCountMask) >> 20;
    const auto exchange_count = (buffer[0] & kExchangeCountMask) >> 28;
    const bool has_special = (flags & kHasSpecialHeader) != 0;
    const auto special = has_special ? buffer[kHipcHeaderWords] : 0;
    const bool sends_pid = (special & kSendPid) != 0;
    const auto copy_count = (special & kCopyHandleMask) >> 1;
    const auto move_count = (special & kMoveHandleMask) >> 5;
    const std::size_t raw_words = flags & kRawWordCountMask;
    const std::size_t copy_start = kHipcHeaderWords + (has_special ? 1 : 0) + (sends_pid ? 2 : 0);
    const auto pointer_start = copy_start + copy_count + move_count;
    const auto alias_start = pointer_start + pointer_count * kPointerWords;
    const auto receive_start = alias_start + alias_count * kMapAliasWords;
    const auto raw_start = receive_start + (receive_count + exchange_count) * kMapAliasWords;
    // Decode enough of an unsupported packet to identify it without dispatching it.
    auto cmif = CmifData(buffer, raw_start, raw_words);
    if (call) {
        ObserveRequest(*call, tag, is_domain, cmif);
    }
    if (exchange_count || (flags & ~(kHasSpecialHeader | kRawWordCountMask | kReceiveStaticModeMask)) != 0 ||
        receive_count > 3 || ((receive_count || pointer_count || alias_count) && !is_request) ||
        (special & ~(kSendPid | kCopyHandleMask)) != 0 || (has_special && special == 0)) {
        return std::unexpected(kUnsupported);
    }
    if (raw_start > buffer.size() || raw_words > buffer.size() - raw_start) {
        return std::unexpected(kInvalidArgument);
    }
    if (receive_static_mode != 0) {
        // Auto-select clients can use map-alias outputs with inactive C descriptors.
        const auto receive_list = raw_start + raw_words;
        const auto statics = receive_static_mode == kOneReceiveStatic ? 1u :
                             receive_static_mode == kTwoReceiveStatics ? 2u : 0u;
        if (!is_request || statics == 0 || receive_count != statics || raw_words == 0) {
            return std::unexpected(kUnsupported);
        }
        if (receive_list > buffer.size() - 2 * statics) {
            return std::unexpected(kInvalidArgument);
        }
        for (unsigned i = 0; i < statics; ++i) {
            if (buffer[receive_list + 2 * i + 1] >> 16 != 0) {
                return std::unexpected(kUnsupported);
            }
        }
        // Inactive receive statics leave their inline pointer-size entries unspecified.
        cmif = CmifData(buffer, raw_start, raw_words - 1);
    }
    const auto pointers = std::span(buffer).subspan(pointer_start, alias_start - pointer_start);
    const auto aliases = std::span(buffer).subspan(alias_start, receive_start - alias_start);
    std::array<MapAliasBuffer, 3> receive_buffers{};
    for (std::size_t i = 0; i < receive_count; ++i) {
        const auto words = std::span(buffer).subspan(receive_start + i * kMapAliasWords).first<kMapAliasWords>();
        const auto descriptor = DecodeMapAlias(words);
        if (descriptor.mode != kMapAliasNormal && descriptor.mode != kMapAliasNonSecure) {
            return std::unexpected(kUnsupported);
        }
        receive_buffers[i] = descriptor;
    }
    if (tag == kCmifClose || tag == kTipcClose) {
        if (has_special || raw_words != 0) {
            return std::unexpected(kInvalidArgument);
        }
        return IpcRequest{
            .protocol = tag == kTipcClose ? IpcProtocol::kTipc : IpcProtocol::kCmif,
            .type = IpcRequestType::kClose,
        };
    }
    if (tag >= kTipcCommandBase) {
        if (copy_count != 0) {
            return std::unexpected(kUnsupported);
        }
        return IpcRequest{
            .protocol = IpcProtocol::kTipc, .type = IpcRequestType::kRequest,
            .command = static_cast<std::uint32_t>(tag - kTipcCommandBase), .sends_pid = sends_pid,
            .payload = std::span(buffer).subspan(raw_start, raw_words),
        };
    }
    if (!is_request && !IsCmifControl(tag)) {
        return std::unexpected(kUnsupported);
    }

    if (raw_words < kCmifPaddingWords) {
        return std::unexpected(kInvalidArgument);
    }
    auto data_bytes = cmif.size_bytes();
    std::optional<std::uint32_t> domain_object, input_object;
    if (is_domain && is_request) {
        if (cmif.size() < kDomainHeaderWords || cmif[1] == 0) {
            return std::unexpected(kInvalidArgument);
        }
        const auto header = cmif[0];
        domain_object = cmif[1];
        cmif = cmif.subspan(kDomainHeaderWords);
        const auto operation = header & 0xff;
        const auto object_count = (header >> 8) & 0xff;
        const auto data_size = header >> 16;
        if (object_count > 1) {
            return std::unexpected(kUnsupported);
        }
        if (object_count) {
            // CMIF input IDs follow the declared byte payload, before its alignment padding.
            if (operation != kDomainSendMessage || data_size + sizeof(std::uint32_t) > cmif.size_bytes()) {
                return std::unexpected(kInvalidArgument);
            }
            std::memcpy(&input_object.emplace(), std::as_bytes(cmif).data() + data_size, sizeof(std::uint32_t));
            cmif = cmif.first(cmif.size() - 1);
        }
        if (data_size > cmif.size_bytes() || cmif.size_bytes() - data_size >= sizeof(std::uint32_t)) {
            return std::unexpected(kInvalidArgument);
        }
        data_bytes = data_size;
        if (operation == kDomainCloseObject && !sends_pid && receive_count == 0 && pointers.empty() && aliases.empty() &&
            copy_count == 0 && cmif.empty()) {
            return IpcRequest{.protocol = IpcProtocol::kCmif, .type = IpcRequestType::kCloseObject,
                              .domain_object = domain_object};
        }
        if (operation != kDomainSendMessage) {
            return std::unexpected(kInvalidArgument);
        }
    }
    const std::uint32_t max_version = tag == kCmifRequestWithContext || tag == kCmifControlWithContext ? 1 : 0;
    if (data_bytes < kCmifHeaderWords * sizeof(std::uint32_t) || cmif[0] != kCmifInMagic || cmif[1] > max_version) {
        return std::unexpected(kInvalidArgument);
    }
    return IpcRequest{
        .protocol = IpcProtocol::kCmif, .type = is_request ? IpcRequestType::kRequest : IpcRequestType::kControl,
        .command = cmif[2], .sends_pid = sends_pid,
        .payload = cmif.subspan(kCmifHeaderWords), .domain_object = domain_object, .input_object = input_object,
        .receive_buffers = receive_buffers, .receive_count = receive_count,
        .send_pointer_words = pointers, .send_alias_words = aliases,
        .copied_handles = std::span(buffer).subspan(copy_start, copy_count),
        .payload_bytes = data_bytes - kCmifHeaderWords * sizeof(std::uint32_t),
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

std::uint64_t ReadU64(std::span<const std::uint32_t> words, std::size_t first) {
    return words[first] | (std::uint64_t{words[first + 1]} << 32);
}

bool IsDefaultDisplay(std::span<const std::uint32_t> name) {
    constexpr char expected[0x40] = "Default";
    return std::ranges::equal(std::as_bytes(name), std::as_bytes(std::span(expected)));
}

std::optional<ProducerCrops::Arguments> ReadProducerArguments(const GuestMemory& memory, MapAliasBuffer input,
                                                                  std::size_t count) {
    // ParcelHeader followed by strict-mode policy, the UTF-16 interface token, and the request fields.
    constexpr char16_t interface[] = u"android.gui.IGraphicBufferProducer";
    constexpr auto token_end = (8 + sizeof(interface) + 3) & ~std::size_t{3};
    std::array<std::uint32_t, 4> header{};
    const auto body_size = token_end + count * sizeof(std::uint32_t);
    if (input.size != sizeof(header) + body_size ||
        !memory.Read(input.address, std::as_writable_bytes(std::span(header))) ||
        header != std::array<std::uint32_t, 4>{static_cast<std::uint32_t>(body_size), sizeof(header), 0,
                                               static_cast<std::uint32_t>(input.size)}) {
        return std::nullopt;
    }
    const auto body = input.address + sizeof(header);
    std::array<std::uint32_t, 2> token_header{};
    std::array<char16_t, std::size(interface)> token{};
    ProducerCrops::Arguments arguments{};
    if (!memory.Read(body, std::as_writable_bytes(std::span(token_header))) ||
        token_header != std::array<std::uint32_t, 2>{0x100, std::size(interface) - 1} ||
        !memory.Read(body + sizeof(token_header), std::as_writable_bytes(std::span(token))) ||
        !std::ranges::equal(token, interface) ||
        !memory.Read(body + token_end, std::as_writable_bytes(std::span(arguments).first(count)))) {
        return std::nullopt;
    }
    return arguments;
}

constexpr CommandBuffer EncodeReply(const IpcRequest& request, const auto& reply, std::size_t& end) {
    CommandBuffer buffer{};
    const bool returns_object = request.domain_object && reply.new_object;
    std::size_t raw_start = kHipcHeaderWords;
    if (reply.move_handle != 0 || reply.copy_handle != 0) {
        buffer[1] = kHasSpecialHeader;
        buffer[2] = reply.copy_handle ? kCopyOneHandle : kMoveOneHandle;
        buffer[3] = reply.copy_handle ? reply.copy_handle : reply.move_handle;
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
    end = payload_start + reply.payload_words;
    if (returns_object) {
        buffer[end++] = reply.new_object->id;
    }
    buffer[1] |= static_cast<std::uint32_t>(end - raw_start);
    return buffer;
}

// A copied kernel handle occupies the HIPC special header, independently of the
// domain output count and IDs in the aligned raw section.
static_assert([] {
    const IpcRequest request{.protocol = IpcProtocol::kCmif, .type = IpcRequestType::kRequest, .domain_object = 7};
    const struct {
        std::uint32_t move_handle = 0, copy_handle = 0x10002, result = 0;
        std::array<std::uint32_t, 1> payload{42};
        std::size_t payload_words = 1;
        std::optional<NewDomainObject> new_object{NewDomainObject{0, 8, IpcService::kAppletProxy}};
    } reply;
    std::size_t end;
    const auto words = EncodeReply(request, reply, end);
    return end == 14 && words[1] == (kHasSpecialHeader | 10) && words[2] == kCopyOneHandle &&
           words[3] == 0x10002 && words[4] == 1 && words[8] == kCmifOutMagic && words[10] == 0 &&
           words[12] == 42 && words[13] == 8;
}());

bool WriteReply(GuestMemory& memory, std::uint64_t address, const IpcRequest& request, const IpcReply& reply) {
    std::size_t end;
    const auto buffer = EncodeReply(request, reply, end);
    const auto output = reply.output;
    // Both mappings have been checked, and neither changes during a synchronous call.
    if (!output.empty() &&
        (!request.Output() || output.size() > request.Output()->size ||
         !memory.Write(request.Output()->address, output))) {
        return false;
    }
    return memory.Write(address, std::as_bytes(std::span(buffer).first(end)));
}

}  // namespace

std::string_view IpcCall::Issue(std::uint32_t transport) const {
    if (!romfs_error.empty()) {
        return "romfs_read_failed";
    }
    if (transport == kUnsupported) {
        return "unsupported_request";
    }
    if (result == kServiceNotRegistered) {
        return "unknown_service";
    }
    if (result == kUnknownCommand || result == kTipcInvalidMethod) {
        return "unknown_command";
    }
    if (service == "fsp-srv" && command == kOpenDataStorageByCurrentProcess && result == kFsTargetNotFound) {
        return "missing_romfs";
    }
    // A known interface can reject a command's layout before dispatch reaches its command switch.
    if (command && transport == kInvalidArgument) {
        return "invalid_request";
    }
    return {};
}

Ipc::Ipc(std::uint32_t bootstrap_thread_handle, std::array<char, 8> language_code, nx::StoragePtr romfs,
         std::uint64_t process_id, std::unique_ptr<const SharedFonts> font_overrides,
         std::uint64_t program_id, std::filesystem::path save_directory, bool ephemeral_save)
    : saves_(std::move(save_directory), ephemeral_save),
      program_id_(program_id),
      language_code_(std::bit_cast<decltype(language_code_)>(language_code)),
      romfs_(std::move(romfs)),
      font_overrides_(std::move(font_overrides)),
      process_id_(process_id),
      bootstrap_thread_handle_(bootstrap_thread_handle) {}

bool Ipc::StartAudio(const std::filesystem::path& path, bool playback) {
    if (!audio.Open(path, playback)) return false;
    // Keep feeding the endpoint even when audout queues a long buffer and
    // waits for its completion without making any further service calls.
    if (playback || !path.empty()) {
        audio_worker_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                AudioClock::time_point next;
                {
                    std::lock_guard lock(mutex_);
                    audio.Advance(AudioClock::now());
                    next = audio.Next();
                }
                std::this_thread::sleep_until(next);
            }
        });
    }
    return true;
}

bool Ipc::FinishAudio(AudioOutputStats& stats) {
    audio_worker_ = {};
    audio.Advance(AudioClock::now());
    return audio.Finish(&stats);
}

Ipc::Session* Ipc::Find(std::uint32_t handle) {
    const auto session = std::ranges::find(sessions_, handle, &Session::handle);
    return handle != 0 && session != sessions_.end() ? &*session : nullptr;
}

Ipc::Connection Ipc::Open(IpcService service, bool registered, SaveObject save) {
    const auto object = std::ranges::find(session_objects_, 0u, &SessionObject::id);
    if (object == session_objects_.end()) {
        return {kOutOfHandles};
    }
    const auto opened = Open(*object);
    if (opened.handle != 0) {
        *object = {.id = opened.handle, .service = service, .registered = registered, .save = std::move(save)};
    }
    return opened;
}

Ipc::Connection Ipc::Open(SessionObject& object) {
    const auto free = std::ranges::find(sessions_, 0u, &Session::handle);
    if (next_handle_ == bootstrap_thread_handle_) {
        ++next_handle_;
    }
    if (free == sessions_.end() || next_handle_ >= kCurrentThreadHandle) {
        return {kOutOfHandles};
    }
    *free = Session{.handle = next_handle_++, .object = &object};
    return {0, free->handle};
}

Ipc::Connection Ipc::ConnectToNamedPort(const GuestMemory& memory, std::uint64_t name_address) {
    std::array<char, 12> name{};
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (!memory.Read(name_address + i, std::as_writable_bytes(std::span(&name[i], 1)))) {
            return {kResultInvalidPointer};
        }
        if (name[i] == '\0') {
            const std::lock_guard lock(mutex_);
            return std::string_view(name.data(), i) == "sm:" ? Open(IpcService::kManager) : Connection{kPortNotFound};
        }
    }
    return {kOutOfRange};
}

bool Ipc::CloseHandle(std::uint32_t handle) {
    const std::lock_guard lock(mutex_);
    return CloseLocked(handle);
}

bool Ipc::CloseLocked(std::uint32_t handle) {
    if (auto* session = Find(handle)) {
        Detach(*session);
        *session = {};
        return true;
    }
    return false;
}

void Ipc::Detach(Session& session) {
    auto* const object = std::exchange(session.object, nullptr);
    if (object && std::ranges::find(sessions_, object, &Session::object) == sessions_.end()) {
        if (object->renderer || object->out) audio.Advance(AudioClock::now());
        if (object->domain) {
            CloseDomainObjects(object->id);
        }
        *object = {};
    }
}

bool Ipc::HasHandle(std::uint32_t handle, IpcService service) const {
    return handle != 0 && std::ranges::any_of(sessions_, [=](const Session& session) {
        return session.handle == handle && session.object && session.object->service == service;
    });
}

std::string_view IpcEvent::Name() const { return ServiceName(kind); }

std::optional<IpcEvent> Ipc::WaitEvent(std::uint32_t handle) const {
    const std::lock_guard lock(mutex_);
    for (const auto service : {IpcService::kAppletMessageEvent, IpcService::kAppletLaunchableEvent,
                               IpcService::kIdleEvent, IpcService::kDisplayVsyncEvent}) {
        if (HasHandle(handle, service)) {
            return IpcEvent{service, {}};
        }
    }
    const auto session = std::ranges::find(sessions_, handle, &Session::handle);
    if (handle && session != sessions_.end() && session->object &&
        session->object->service == IpcService::kAudioRendererEvent) {
        return IpcEvent{IpcService::kAudioRendererEvent, session->object->renderer_event};
    }
    if (handle && session != sessions_.end() && session->object &&
        session->object->service == IpcService::kAudioOutEvent) {
        return IpcEvent{IpcService::kAudioOutEvent, {}, {}, session->object->out_event};
    }
    if (handle && session != sessions_.end() && session->object && session->object->event_signal) {
        const auto& signal = session->object->event_signal;
        return IpcEvent{IpcService::kManualResetEvent, {}, signal, {}, signal->generation};
    }
    return std::nullopt;
}

std::chrono::steady_clock::time_point Ipc::EventDeadline(const IpcEvent& event) const {
    using Clock = std::chrono::steady_clock;
    const std::lock_guard lock(mutex_);
    if (event.kind == IpcService::kDisplayVsyncEvent) {
        return vsync_deadline_;
    }
    if (const auto out = event.out.lock()) return out->Deadline(audio.Next());
    if (const auto audio = event.renderer.lock()) {
        return audio->EventDeadline();
    }
    if (event.event_signal) {
        return event.event_signal->signalled || event.event_signal->generation != event.generation
                   ? Clock::time_point::min() : Clock::time_point::max();
    }
    const bool ready = event.kind == IpcService::kAppletLaunchableEvent ||
                       (event.kind == IpcService::kAppletMessageEvent && initial_focus_pending_);
    return ready ? Clock::time_point::min() : Clock::time_point::max();
}

std::uint32_t Ipc::ClearEvent(std::uint32_t handle, bool reset) {
    const std::lock_guard lock(mutex_);
    const auto* session = Find(handle);
    if (!session || !session->object) {
        return kResultInvalidHandle;
    }
    if (auto& signal = session->object->event_signal) {
        return std::exchange(signal->signalled, false) || !reset ? 0 : kInvalidState;
    }
    if (session->object->service == IpcService::kAppletLaunchableEvent) {
        return 0;
    }
    const auto now = std::chrono::steady_clock::now();
    if (session->object->service == IpcService::kAudioOutEvent) {
        audio.Advance(now);
        auto out = session->object->out_event.lock();
        return out && std::exchange(out->signalled, false) ? 0 : reset ? kInvalidState : 0;
    }
    if (session->object->service == IpcService::kAudioRendererEvent) {
        audio.Advance(now);
        const auto audio = session->object->renderer_event.lock();
        return audio && audio->ClearEvent(now) ? 0 : reset ? kInvalidState : 0;
    }
    if (session->object->service != IpcService::kDisplayVsyncEvent) {
        return kResultInvalidHandle;
    }
    if (vsync_deadline_ > now) {
        return reset ? kInvalidState : 0;
    }
    vsync_deadline_ += kVsyncPeriod * ((now - vsync_deadline_) / kVsyncPeriod + 1);
    return 0;
}

Ipc::Connection Ipc::CreateTransferMemory(const GuestMemory& memory, std::uint64_t address,
                                           std::uint64_t size, std::uint32_t permission) {
    constexpr auto page = kBootStackPageSize;
    if (address == 0 || address % page) {
        return {kInvalidAddress};
    }
    if (size == 0 || size % page || size > UINT64_MAX - address || !std::in_range<std::size_t>(size)) {
        return {kInvalidSize};
    }
    if (permission != 0 && permission != 1 && permission != 3) {
        return {kInvalidPermission};
    }
    const std::lock_guard lock(mutex_);
    if (!memory.CanAccess(address, size, GuestAccess::kRead | GuestAccess::kWrite) ||
        std::ranges::any_of(session_objects_, [&](const SessionObject& object) {
            return object.transfer_size && address < object.transfer_address + object.transfer_size &&
                   object.transfer_address < address + size;
        })) {
        return {kInvalidCurrentMemory};
    }
    const auto opened = Open(IpcService::kTransferMemory);
    if (opened.handle) {
        auto& object = *Find(opened.handle)->object;
        object.transfer_address = address;
        object.transfer_size = size;
    }
    return opened;
}

std::optional<IpcService> Ipc::SharedMemory(std::uint32_t handle) const {
    const std::lock_guard lock(mutex_);
    const auto session = std::ranges::find_if(sessions_, [handle](const Session& entry) {
        return entry.handle == handle && entry.object && IsSharedMemory(entry.object->service);
    });
    return session == sessions_.end() ? std::nullopt : std::optional{session->object->service};
}

Ipc::DomainObject* Ipc::FindDomainObject(std::uint32_t owner, std::uint32_t id) {
    const auto found = std::ranges::find(objects_, id, &DomainObject::id);
    return id != 0 && found != objects_.end() && found->owner == owner ? &*found : nullptr;
}

IpcReply Ipc::StageDomainObject(IpcService service, SaveObject save) const {
    const auto free = std::ranges::find(objects_, 0u, &DomainObject::id);
    if (free == objects_.end() || next_domain_id_ == 0) {
        return IpcReply{.result = kOutOfDomains};
    }
    return IpcReply{.new_object = NewDomainObject{
        .slot = static_cast<std::size_t>(free - objects_.begin()), .id = next_domain_id_, .service = service,
    }, .new_save = std::move(save)};
}

IpcReply Ipc::OpenSaveObject(const IpcRequest& request, IpcService service, SaveObject save) {
    if (request.domain_object) {
        return StageDomainObject(service, std::move(save));
    }
    const auto opened = Open(service, false, std::move(save));
    return IpcReply{.result = opened.result, .move_handle = opened.handle};
}

void Ipc::CloseDomainObjects(std::uint32_t owner) {
    for (auto& object : objects_) {
        if (object.owner == owner) {
            object = {};
        }
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchControl(SessionObject& session, const IpcRequest& request) {
    if (request.command == kQueryPointerBufferSize) {
        if (request.sends_pid || !request.payload.empty()) {
            return std::unexpected(kInvalidArgument);
        }
        const auto size = session.service == IpcService::kHid ? kHidPointerBufferSize :
                          session.service == IpcService::kFilesystem || session.service == IpcService::kSaveFilesystem
                          ? kFsPointerBufferSize : 0;
        return IpcReply{.payload = {size}, .payload_words = 1};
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
            auto reply = StageDomainObject(session.service, session.save);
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
            const auto* object = FindDomainObject(session.id, request.payload[0]);
            if (!object) {
                return IpcReply{.result = kDomainObjectNotFound};
            }
            if (object->storage || object->applet) {
                return std::unexpected(kUnsupported);
            }
            const auto copy = Open(object->service, object->service == IpcService::kFilesystem && session.registered,
                                   object->save);
            return IpcReply{.result = copy.result, .move_handle = copy.handle};
        }
        case kCloneCurrentObject: {
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            const auto clone = Open(session);
            return IpcReply{.result = clone.result, .move_handle = clone.handle};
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
            return IpcReply{.payload = {language_code_[0], language_code_[1]}, .payload_words = 2};
        case kMakeLanguageCode: {
            if (!valid_input(1)) {
                return std::unexpected(kInvalidArgument);
            }
            const auto index = request.payload[0];
            if (index >= codes.size()) {
                return IpcReply{.result = kInvalidLanguage};
            }
            const auto code = std::bit_cast<decltype(language_code_)>(codes[index]);
            return IpcReply{.payload = {code[0], code[1]}, .payload_words = 2};
        }
        case kGetAvailableLanguageCodes2: {
            if (!valid_input(0) || !request.Output()) {
                return std::unexpected(kInvalidArgument);
            }
            const auto count = static_cast<std::size_t>(
                std::min<std::uint64_t>(request.Output()->size / sizeof(kLanguageCodes[0]), codes.size()));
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

std::expected<IpcReply, std::uint32_t> Ipc::DispatchFilesystem(const SessionObject& session, const IpcRequest& request,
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
        case kGetGlobalAccessLogMode:
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            return session.registered ? IpcReply{.payload_words = 1} : IpcReply{.result = kFsNotInitialized};
        case kOpenSaveDataFileSystem: {
            if (request.sends_pid || request.payload.size() != 18) {
                return std::unexpected(kInvalidArgument);
            }
            if (!session.registered) {
                return IpcReply{.result = kFsNotInitialized};
            }
            const auto program = ReadU64(request.payload, 2);
            const save::AccountId uid{ReadU64(request.payload, 4), ReadU64(request.payload, 6)};
            // Application ID zero selects the running title. The local account owns a primary account save.
            if ((request.payload[0] & 255u) != 1 || request.payload[10] != 1 ||
                ReadU64(request.payload, 8) != 0 || (program != 0 && program != program_id_) || uid != kLocalUserId) {
                return IpcReply{.result = save::kTargetNotFound};
            }
            auto mount = saves_.Open(program_id_, uid);
            return mount ? OpenSaveObject(request, IpcService::kSaveFilesystem, std::move(*mount))
                         : IpcReply{.result = mount.error()};
        }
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

namespace {

bool SavePaths(const IpcRequest& request, const GuestMemory& memory,
               std::span<std::array<char, kFsPathSize>> paths) {
    const auto pointers = request.send_pointer_words.size() / kPointerWords;
    const auto aliases = request.send_alias_words.size() / kMapAliasWords;
    if ((pointers != 0 && pointers != paths.size()) || (aliases != 0 && aliases != paths.size())) {
        return false;
    }
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const auto x = pointers ? DecodePointer(request.send_pointer_words.subspan(i * kPointerWords).first<kPointerWords>())
                                : PointerBuffer{};
        const auto a = aliases ? DecodeMapAlias(request.send_alias_words.subspan(i * kMapAliasWords).first<kMapAliasWords>())
                               : MapAliasBuffer{};
        const auto size = x.size ? x.size : a.size;
        if (size != kFsPathSize || (x.size && (x.index != i || a.size)) || (a.size && a.mode != kMapAliasNormal) ||
            !memory.Read(x.size ? x.address : a.address, std::as_writable_bytes(std::span(paths[i]))) ||
            std::ranges::find(paths[i], '\0') == paths[i].end()) {
            return false;
        }
    }
    return true;
}

IpcReply SaveSize(std::uint64_t size) {
    return {.payload = {static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size >> 32)}, .payload_words = 2};
}

IpcReply SaveStatus(const save::Result<void>& result) {
    return {.result = result ? 0u : result.error()};
}

std::uint32_t SaveFileError(const Error& error) {
    return error.code() == Errc::kNotFound ? save::kPathNotFound : save::kIoError;
}

std::expected<IpcReply, std::uint32_t> SaveFileRequest(
    const SaveFile& file, const IpcRequest& request, GuestMemory& memory) {
    if (!request.send_pointer_words.empty()) {
        return std::unexpected(kInvalidArgument);
    }
    if (request.command > 4) {
        return IpcReply{.result = kUnknownCommand};
    }
    const bool reading = request.command == 0;
    const bool writing = request.command == 1;
    const auto words = (reading || writing) ? 6u : request.command == 3 ? 2u : 0u;
    if (request.payload.size() != words || request.receive_count != (reading ? 1u : 0u) ||
        request.send_alias_words.size() != (writing ? kMapAliasWords : 0u)) {
        return std::unexpected(kInvalidArgument);
    }
    if (request.command == 4) {
        return SaveSize(std::filesystem::file_size(file.path));
    }

    const auto offset = (reading || writing) ? ReadU64(request.payload, 2) : 0;
    auto length = (reading || writing) ? ReadU64(request.payload, 4) :
                  request.command == 3 ? ReadU64(request.payload, 0) : 0;
    if (offset > INT64_MAX) {
        return IpcReply{.result = save::kInvalidOffset};
    }
    if (length > INT64_MAX - offset) {
        return IpcReply{.result = save::kInvalidSize};
    }
    constexpr std::size_t chunk_size = 64 * 1024;
    if (reading) {
        const auto& output = *request.Output();
        if (request.payload[0] != 0 || length > output.size) {
            return std::unexpected(kInvalidArgument);
        }
        if ((file.mode & save::kRead) == 0) {
            return IpcReply{.result = save::kPermissionDenied};
        }
        auto source = InputFile::Open(file.path);
        if (!source) {
            return IpcReply{.result = SaveFileError(source.error())};
        }
        if (offset > source->Size()) {
            return IpcReply{.result = save::kInvalidOffset};
        }
        length = std::min(length, source->Size() - offset);
        std::array<std::byte, chunk_size> buffer{};
        for (std::uint64_t position = 0; position < length;) {
            auto chunk = std::span(buffer).first(static_cast<std::size_t>(std::min<std::uint64_t>(chunk_size, length - position)));
            if (const auto status = source->ReadAt(offset + position, chunk); !status) {
                return IpcReply{.result = SaveFileError(status.error())};
            }
            if (!memory.Write(output.address + position, chunk)) {
                return std::unexpected(kInvalidCurrentMemory);
            }
            position += chunk.size();
        }
        return SaveSize(length);
    }

    if ((file.mode & save::kWrite) == 0) {
        return request.command == 2 ? IpcReply{} : IpcReply{.result = save::kPermissionDenied};
    }
    MapAliasBuffer input{};
    if (writing) {
        input = DecodeMapAlias(request.send_alias_words.first<kMapAliasWords>());
        if (request.payload[0] > 1 || (input.mode != kMapAliasNormal && input.mode != kMapAliasNonSecure) ||
            length > input.size) {
            return std::unexpected(kInvalidArgument);
        }
        if (length != 0 && (file.mode & save::kAppend) == 0 && offset + length > std::filesystem::file_size(file.path)) {
            return IpcReply{.result = save::kInvalidSize};
        }
    }

    auto output = OutputFile::OpenExisting(file.path);
    if (!output) {
        return IpcReply{.result = SaveFileError(output.error())};
    }
    if (writing) {
        std::array<std::byte, chunk_size> buffer{};
        for (std::uint64_t position = 0; position < length;) {
            auto chunk = std::span(buffer).first(static_cast<std::size_t>(std::min<std::uint64_t>(chunk_size, length - position)));
            if (!memory.Read(input.address + position, chunk)) {
                return std::unexpected(kInvalidCurrentMemory);
            }
            if (const auto status = output->WriteAt(offset + position, chunk); !status) {
                return IpcReply{.result = SaveFileError(status.error())};
            }
            position += chunk.size();
        }
    }
    if (request.command == 3) {
        if (const auto status = output->SetSize(length); !status) {
            return IpcReply{.result = SaveFileError(status.error())};
        }
    }
    if (request.command == 2 || (writing && request.payload[0] == 1)) {
        if (const auto status = output->Flush(); !status) {
            return IpcReply{.result = SaveFileError(status.error())};
        }
    }
    const auto status = output->Close();
    return IpcReply{.result = status ? 0u : SaveFileError(status.error())};
}

std::expected<IpcReply, std::uint32_t> SaveDirectoryRequest(SaveDirectory& directory,
                                                           const IpcRequest& request, GuestMemory& memory) {
    if (!request.payload.empty() || !request.send_pointer_words.empty() || !request.send_alias_words.empty()) {
        return std::unexpected(kInvalidArgument);
    }
    if (request.command == 1 && !request.Output()) {
        return SaveSize(directory.entries.size());
    }
    if (request.command != 0) {
        return IpcReply{.result = kUnknownCommand};
    }
    const auto* output = request.Output();
    if (!output || output->size % sizeof(SaveDirectoryEntry) != 0) {
        return std::unexpected(kInvalidArgument);
    }
    const auto unread = std::span(directory.entries).subspan(directory.position);
    const auto count = std::min<std::uint64_t>(unread.size(), output->size / sizeof(SaveDirectoryEntry));
    if (count && !memory.Write(output->address, std::as_bytes(unread.first(count)))) {
        return std::unexpected(kInvalidCurrentMemory);
    }
    directory.position += count;
    return SaveSize(count);
}

}  // namespace

std::expected<IpcReply, std::uint32_t> Ipc::DispatchSave(
    IpcService service, const SaveObject& object, const IpcRequest& request, GuestMemory& memory) {
    if (request.sends_pid) {
        return std::unexpected(kInvalidArgument);
    }
    namespace fs = std::filesystem;
    try {
        if (service == IpcService::kSaveFile) {
            return SaveFileRequest(*std::get<std::shared_ptr<SaveFile>>(object), request, memory);
        }
        if (service == IpcService::kSaveDirectory) {
            return SaveDirectoryRequest(*std::get<std::shared_ptr<SaveDirectory>>(object), request, memory);
        }

        const auto& mount = std::get<std::shared_ptr<SaveMount>>(object);
        const auto command = request.command;
        if (command > 13) {
            return IpcReply{.result = kUnknownCommand};
        }
        const auto words = command == 0 ? 4u : command == 8 || command == 9 ? 1u : 0u;
        if (request.payload.size() != words) {
            return std::unexpected(kInvalidArgument);
        }
        std::array<std::array<char, kFsPathSize>, 2> paths{};
        const auto path_count = command == 10 ? 0u : command == 5 || command == 6 ? 2u : 1u;
        if (!SavePaths(request, memory, std::span(paths).first(path_count))) {
            return std::unexpected(kInvalidArgument);
        }
        if (command == 10) {  // Commit
            return SaveStatus(mount->Commit());
        }
        auto resolved = mount->Resolve(paths[0].data());
        if (!resolved) {
            return IpcReply{.result = resolved.error()};
        }
        const auto& path = *resolved;
        const auto type = fs::symlink_status(path).type();
        const bool file = type == fs::file_type::regular;
        const bool directory = type == fs::file_type::directory;
        switch (command) {
            case 0:  // CreateFile
            case 2: {  // CreateDirectory
                if (type != fs::file_type::not_found) {
                    return IpcReply{.result = save::kPathAlreadyExists};
                }
                if (!fs::is_directory(path.parent_path())) {
                    return IpcReply{.result = save::kPathNotFound};
                }
                if (command == 2) {
                    return IpcReply{.result = fs::create_directory(path) ? 0u : save::kPathAlreadyExists};
                }
                const auto length = ReadU64(request.payload, 2);
                if (request.payload[0] != 0) {
                    return std::unexpected(kInvalidArgument);
                }
                if (length > INT64_MAX) {
                    return IpcReply{.result = save::kInvalidSize};
                }
                auto created = OutputFile::Create(path, true);
                if (!created) {
                    return IpcReply{.result = SaveFileError(created.error())};
                }
                const auto resized = created->SetSize(length);
                const auto closed = created->Close();
                if (!resized || !closed) {
                    std::error_code ignored;
                    fs::remove(path, ignored);
                    return IpcReply{.result = save::kIoError};
                }
                return IpcReply{};
            }
            case 1:  // DeleteFile
            case 3:  // DeleteDirectory
            case 4:  // DeleteDirectoryRecursively
            case 13:  // CleanDirectoryRecursively
                if (command == 1 ? !file : !directory) {
                    return IpcReply{.result = save::kPathNotFound};
                }
                if ((path == mount->root() && command != 13) || mount->InUse(path)) {
                    return IpcReply{.result = save::kTargetLocked};
                }
                if (command == 4) {
                    fs::remove_all(path);
                } else if (command == 13) {
                    for (const auto& entry : fs::directory_iterator(path)) {
                        fs::remove_all(entry);
                    }
                } else {
                    fs::remove(path);
                }
                return IpcReply{};
            case 5:  // RenameFile
            case 6: {  // RenameDirectory
                if (command == 5 ? !file : !directory) {
                    return IpcReply{.result = save::kPathNotFound};
                }
                auto target = mount->Resolve(paths[1].data());
                if (!target) {
                    return IpcReply{.result = target.error()};
                }
                if (path == mount->root() || mount->InUse(path)) {
                    return IpcReply{.result = save::kTargetLocked};
                }
                if (fs::exists(*target)) {
                    return IpcReply{.result = save::kPathAlreadyExists};
                }
                fs::rename(path, *target);
                return IpcReply{};
            }
            case 7:  // GetEntryType
                return file || directory ? IpcReply{.payload = {file ? 1u : 0u}, .payload_words = 1}
                                         : IpcReply{.result = save::kPathNotFound};
            case 8: {  // OpenFile
                const auto mode = request.payload[0];
                if ((mode & ~(save::kRead | save::kWrite | save::kAppend)) || !(mode & (save::kRead | save::kWrite)) ||
                    ((mode & save::kAppend) && !(mode & save::kWrite))) {
                    return std::unexpected(kInvalidArgument);
                }
                if (!file) {
                    return IpcReply{.result = save::kPathNotFound};
                }
                return OpenSaveObject(request, IpcService::kSaveFile, std::make_shared<SaveFile>(mount, path, mode));
            }
            case 9: {  // OpenDirectory
                const auto mode = request.payload[0];
                if ((mode & ~(3u | save::kDirectoryNoSize)) || !(mode & 3u)) {
                    return std::unexpected(kInvalidArgument);
                }
                if (!directory) {
                    return IpcReply{.result = save::kPathNotFound};
                }
                auto snapshot = std::make_shared<SaveDirectory>();
                snapshot->owner = mount;
                for (const auto& entry : fs::directory_iterator(path)) {
                    const auto entry_type = entry.symlink_status().type();
                    const bool is_file = entry_type == fs::file_type::regular;
                    if ((is_file && !(mode & 2u)) || (!is_file && (entry_type != fs::file_type::directory || !(mode & 1u)))) {
                        continue;
                    }
                    const auto name = entry.path().filename().u8string();
                    if (name.size() >= save::kMaxPath) {
                        return IpcReply{.result = save::kIoError};
                    }
                    SaveDirectoryEntry result{.type = is_file ? 1u : 0u,
                                              .size = is_file && !(mode & save::kDirectoryNoSize) ? entry.file_size() : 0};
                    std::memcpy(result.name.data(), name.data(), name.size());
                    snapshot->entries.push_back(result);
                }
                std::ranges::sort(snapshot->entries, {}, &SaveDirectoryEntry::name);
                return OpenSaveObject(request, IpcService::kSaveDirectory, std::move(snapshot));
            }
            case 11:  // GetFreeSpaceSize
            case 12: {  // GetTotalSpaceSize
                if (!file && !directory) {
                    return IpcReply{.result = save::kPathNotFound};
                }
                const auto info = fs::space(path);
                return SaveSize(command == 11 ? info.available : info.capacity);
            }
            default:
                return IpcReply{.result = kUnknownCommand};
        }
    } catch (const fs::filesystem_error& error) {
        const auto code = error.code();
        if (code == std::errc::no_such_file_or_directory || code == std::errc::not_a_directory) {
            return IpcReply{.result = save::kPathNotFound};
        }
        if (code == std::errc::file_exists) {
            return IpcReply{.result = save::kPathAlreadyExists};
        }
        return IpcReply{.result = save::kIoError};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchStorage(const IpcRequest& request, GuestMemory& memory,
                                                           IpcCall* call) const {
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
            if (request.sends_pid || !request.Output() || request.payload.size() != 4) {
                return std::unexpected(kInvalidArgument);
            }
            const auto offset = request.payload[0] | (std::uint64_t{request.payload[1]} << 32);
            const auto size = request.payload[2] | (std::uint64_t{request.payload[3]} << 32);
            if (call) {
                call->romfs_read = std::array{offset, size};
            }
            if (offset > INT64_MAX) {
                return IpcReply{.result = kFsInvalidOffset};
            }
            if (size > request.Output()->size) {
                return IpcReply{.result = kFsInvalidSize};
            }
            if (!nx::RangeFits(offset, size, romfs_->Size())) {
                return IpcReply{.result = kFsOutOfRange};
            }
            const auto failed = [&](const Error& error) {
                if (call) {
                    call->romfs_error = error.message();
                }
                return IpcReply{.result = kFsReadFailure};
            };
            if (const auto status = romfs_->CheckRead(offset, size); !status) {
                return failed(status.error());
            }
            // Dispatch checked the complete destination. Stream from the pinned local file with
            // bounded scratch space, committing each chunk after its read completes.
            std::array<std::byte, 64 * 1024> data;
            for (std::uint64_t copied = 0; copied < size;) {
                const auto bytes = std::span(data).first(std::min<std::uint64_t>(data.size(), size - copied));
                if (const auto status = romfs_->Read(offset + copied, bytes); !status) {
                    return failed(status.error());
                }
                if (!memory.Write(request.Output()->address + copied, bytes)) {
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
    if (service == IpcService::kTimeZone && request.command == 101) {  // ToCalendarTimeWithMyRule
        if (request.sends_pid || request.payload_bytes != 8) return std::unexpected(kInvalidArgument);
        // The virtual console uses UTC. Keep save timestamps independent of
        // the host time zone and floor negative times to the preceding day.
        using namespace std::chrono;
        const auto raw = request.payload[0] | (std::uint64_t{request.payload[1]} << 32);
        const sys_seconds instant{seconds{std::bit_cast<std::int64_t>(raw)}};
        if (instant < sys_days{year{1}/January/1} || instant >= sys_days{year::max()/December/31} + days{1})
            return std::unexpected(kOutOfRange);
        const auto date = floor<days>(instant);
        const year_month_day ymd{date};
        const hh_mm_ss clock{instant - date};
        const auto day_of_year = (date - sys_days{ymd.year()/January/1}).count();
        // CalendarTime (8 bytes) followed by CalendarAdditionalInfo (24).
        // Both day indices are zero-based. UTC has no DST or offset.
        return IpcReply{.payload = {
                            static_cast<unsigned>(static_cast<int>(ymd.year())) |
                                (static_cast<unsigned>(ymd.month()) << 16) | (static_cast<unsigned>(ymd.day()) << 24),
                            static_cast<unsigned>(clock.hours().count()) |
                                (static_cast<unsigned>(clock.minutes().count()) << 8) |
                                (static_cast<unsigned>(clock.seconds().count()) << 16),
                            weekday{date}.c_encoding(), static_cast<unsigned>(day_of_year),
                            0x00435455, 0, 0, 0},  // "UTC"
                        .payload_words = 8};
    }
    const bool open = service == IpcService::kTime && request.command < services.size();
    const bool shared = service == IpcService::kTime && request.command == 20;
    const bool get_time = service == IpcService::kSystemClock && request.command == 0;
    if (!open && !shared && !get_time) {
        return IpcReply{.result = kUnknownCommand};
    }
    if (request.sends_pid || !request.payload.empty()) {
        return std::unexpected(kInvalidArgument);
    }
    if (open) {
        if (request.domain_object) {
            return StageDomainObject(services[request.command]);
        }
        const auto session = Open(services[request.command]);
        return IpcReply{.result = session.result, .move_handle = session.handle};
    }
    if (shared) {
        const auto memory = Open(IpcService::kTimeSharedMemory);
        return IpcReply{.result = memory.result, .copy_handle = memory.handle};
    }
    using namespace std::chrono;
    const auto now = static_cast<std::uint64_t>(floor<seconds>(system_clock::now()).time_since_epoch().count());
    return IpcReply{.payload = {static_cast<std::uint32_t>(now), static_cast<std::uint32_t>(now >> 32)},
                    .payload_words = 2};
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchControllerApplet(
    const DomainObject& object, const IpcRequest& request, IpcCall* call) {
    if (object.service == IpcService::kAppletLibrary) {
        if (request.command == 0 || request.command == 3) {  // CreateLibraryApplet
            if (request.payload_bytes != (request.command == 0 ? 8u : 16u)) {
                return std::unexpected(kInvalidArgument);
            }
            if (request.payload[0] != 0xc || request.payload[1] != 0 ||
                (request.command == 3 && ReadU64(request.payload, 2) != 1)) {
                return std::unexpected(kUnsupported);
            }
            auto reply = StageDomainObject(IpcService::kLibraryApplet);
            reply.applet = std::make_shared<ControllerApplet>();
            return reply;
        }
        if (request.command == 10) {  // CreateStorage
            if (request.payload_bytes != 8) {
                return std::unexpected(kInvalidArgument);
            }
            const auto size = ReadU64(request.payload, 0);
            // Bound allocations to the largest supported controller argument.
            if (!size || size > 0x430) {
                return std::unexpected(kInvalidSize);
            }
            auto reply = StageDomainObject(IpcService::kAppletStorage);
            reply.storage = std::make_shared<AppletStorage>(size);
            return reply;
        }
        return IpcReply{.result = kUnknownCommand};
    }

    auto& applet = *object.applet;
    // The SDK sets default launch options before Start.
    if (request.command == 90 && !applet.started && request.payload_bytes == 0x20 &&
        std::ranges::all_of(request.payload, [](auto word) { return word == 0; })) {
        return IpcReply{};
    }
    if (request.payload_bytes != 0) {
        return std::unexpected(kInvalidArgument);
    }
    switch (request.command) {
        case 0: {  // GetAppletStateChangedEvent
            const auto event = Open(IpcService::kManualResetEvent);
            if (event.handle) {
                Find(event.handle)->object->event_signal = applet.signal;
            }
            return IpcReply{.result = event.result, .copy_handle = event.handle};
        }
        case 100: {  // PushInData
            const auto* input = FindDomainObject(object.owner, request.input_object.value_or(0));
            if (!input || input->service != IpcService::kAppletStorage) {
                return std::unexpected(kInvalidArgument);
            }
            if (applet.started || applet.count == applet.inputs.size()) {
                return std::unexpected(kInvalidState);
            }
            applet.inputs[applet.count++] = input->storage->bytes;
            return IpcReply{};
        }
        case 10: {  // Start
            if (applet.started || applet.count != applet.inputs.size()) {
                return std::unexpected(kInvalidState);
            }
            const auto& [common, config, args] = applet.inputs;
            if (common.size() != 0x20 || config.size() != 0x14 || args.size() != 0x430) {
                return std::unexpected(kUnsupported);
            }
            std::array<std::uint32_t, 3> prefix{};
            std::memcpy(prefix.data(), common.data(), sizeof(prefix));
            if (prefix[0] != 1 || prefix[1] != common.size() || prefix[2] < 7 || prefix[2] > 9) {
                return std::unexpected(kUnsupported);
            }
            std::array<std::uint32_t, 5> header{};
            std::memcpy(header.data(), config.data(), config.size());
            if (header[0] != config.size() || header[1] != args.size() || header[2] != 0) {
                return std::unexpected(kUnsupported);
            }
            const bool single = args[5] != std::byte{};
            const bool eligible = (header[3] & npad_published_style_) &&
                (single || (npad_published_style_ != kNpadHandheld && args[0] <= std::byte{1} &&
                            args[1] >= std::byte{1} && args[1] <= std::byte{8}));
            if (!eligible) {
                return std::unexpected(kUnsupported);
            }
            const std::array<std::uint32_t, 3> result{
                1, npad_published_style_ == kNpadHandheld ? kNpadHandheldId : 0u, 0};
            const auto bytes = std::as_bytes(std::span(result));
            applet.output = std::make_shared<AppletStorage>(bytes);
            applet.started = true;
            applet.signal->Signal();
            if (call) {
                call->event_schedule_changed = true;
            }
            return IpcReply{};
        }
        case 30:  // GetResult
            if (!applet.started) {
                return std::unexpected(kInvalidState);
            }
            return IpcReply{};
        case 101: {  // PopOutData
            if (!applet.output) {
                return std::unexpected(kInvalidState);
            }
            auto reply = StageDomainObject(IpcService::kAppletStorage);
            if (reply.new_object) {
                reply.storage = std::move(applet.output);
            }
            return reply;
        }
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchApplet(
    const DomainObject& object, const IpcRequest& request, const GuestMemory& memory, IpcCall* call) {
    const auto service = object.service;
    if (service == IpcService::kAppletRoot && request.command == 0) {
        // OpenApplicationProxy receives the launching process as a copied handle.
        if (!request.sends_pid || request.payload.size() != 2 || request.payload[0] || request.payload[1] ||
            request.copied_handles.size() != 1) {
            return std::unexpected(kInvalidArgument);
        }
        if (request.copied_handles[0] != kCurrentProcessHandle) {
            return std::unexpected(kResultInvalidHandle);
        }
        return StageDomainObject(IpcService::kAppletProxy);
    }
    if (request.sends_pid || !request.copied_handles.empty()) {
        return std::unexpected(kInvalidArgument);
    }
    if (service == IpcService::kAppletLibrary || service == IpcService::kLibraryApplet) {
        return DispatchControllerApplet(object, request, call);
    }
    if (service == IpcService::kAppletSelf) {
        // Preserve the guest setting across self-controller sessions. The
        // host's screen saver and power policy are independent.
        if (request.command == 62) {  // SetIdleTimeDetectionExtension
            if (request.payload_bytes != sizeof(std::uint32_t) || request.payload[0] > 2) {
                return std::unexpected(kInvalidArgument);
            }
            idle_time_extension_ = request.payload[0];
            return IpcReply{};
        }
        if (request.command == 63) {  // GetIdleTimeDetectionExtension
            if (request.payload_bytes) return std::unexpected(kInvalidArgument);
            return IpcReply{.payload = {idle_time_extension_}, .payload_words = 1};
        }
        // The headless application stays in focus and accepts its requested notifications.
        const bool notification = request.command == 11 || request.command == 12 || request.command == 14 ||
                                  request.command == 16;
        const bool focus = request.command == 13;
        if (notification || focus) {
            const auto bytes = focus ? 3u : 1u;
            const auto mask = focus ? 0x00fefefeu : 0xfeu;
            if (request.payload_bytes != bytes || (request.payload[0] & mask) != 0) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{};
        }
    }
    if (service == IpcService::kAppletFunctions && request.command == 1) {  // PopLaunchParameter
        if (request.payload_bytes != sizeof(std::uint32_t) || request.payload[0] < 1 || request.payload[0] > 2) {
            return std::unexpected(kInvalidArgument);
        }
        if (request.payload[0] != 2 || !preselected_user_pending_) {
            return IpcReply{.result = HorizonResult(128, 2)};
        }
        const auto bytes = std::as_bytes(std::span(&kPreselectedUser, 1));
        auto reply = StageDomainObject(IpcService::kAppletStorage);
        reply.storage = std::make_shared<AppletStorage>(bytes);
        reply.consume_launch_parameter = true;
        return reply;
    }
    if (service == IpcService::kAppletCommon && request.command == 66) {  // SetCpuBoostMode
        if (request.payload_bytes != sizeof(std::uint32_t) || request.payload[0] > 1) {
            return std::unexpected(kInvalidArgument);
        }
        // Guest boost modes select Switch clock profiles. Host clock policy is independent.
        return IpcReply{};
    }
    if (service == IpcService::kAppletStorageAccessor && request.command == 10) {  // Write
        if (!object.storage->writable) {
            return std::unexpected(kInvalidPermission);
        }
        // Auto-select sends one inactive X descriptor alongside the active A buffer.
        const auto pointers = request.send_pointer_words;
        const bool inactive = pointers.size() == kPointerWords && !DecodePointer(pointers.first<kPointerWords>()).size;
        if (request.payload_bytes != 8 || request.send_alias_words.size() != kMapAliasWords ||
            (!pointers.empty() && !inactive)) {
            return std::unexpected(kInvalidArgument);
        }
        const auto buffer = DecodeMapAlias(request.send_alias_words.first<kMapAliasWords>());
        const auto offset = ReadU64(request.payload, 0);
        if (buffer.mode != kMapAliasNormal || !nx::RangeFits(offset, buffer.size, object.storage->bytes.size())) {
            return IpcReply{.result = kOutOfRange};
        }
        if (!memory.Read(buffer.address, std::span(object.storage->bytes).subspan(offset, buffer.size))) {
            return std::unexpected(kInvalidCurrentMemory);
        }
        return IpcReply{};
    }
    if (service == IpcService::kAppletStorageAccessor && request.command == 11) {  // Read
        if (request.payload_bytes != sizeof(std::uint64_t) || !request.Output()) {
            return std::unexpected(kInvalidArgument);
        }
        const auto input = std::span(object.storage->bytes);
        const auto offset = ReadU64(request.payload, 0);
        const auto size = request.Output()->size;
        if (!nx::RangeFits(offset, size, input.size())) {
            return IpcReply{.result = kOutOfRange};
        }
        return IpcReply{.output = input.subspan(offset, size)};
    }
    if (!request.payload.empty()) {
        return std::unexpected(kInvalidArgument);
    }
    if (service == IpcService::kAppletStorage && request.command == 0) {  // Open
        auto reply = StageDomainObject(IpcService::kAppletStorageAccessor);
        reply.storage = object.storage;
        return reply;
    }
    if (service == IpcService::kAppletStorageAccessor && request.command == 0) {  // GetSize
        return IpcReply{.payload = {static_cast<std::uint32_t>(object.storage->bytes.size())}, .payload_words = 2};
    }
    if (service == IpcService::kAppletSelf && request.command == 1) {  // LockExit
        // Headless startup has no applet manager requesting a process exit.
        return IpcReply{};
    }
    if (service == IpcService::kAppletSelf && request.command == 9) {  // GetLibraryAppletLaunchableEvent
        const auto event = Open(IpcService::kAppletLaunchableEvent);
        return IpcReply{.result = event.result, .copy_handle = event.handle};
    }
    // The process stays in focus. GPU failures return through the host graphics diagnostics.
    if ((service == IpcService::kAppletSelf && request.command == 91) ||  // GetAccumulatedSuspendedTickChangedEvent
        (service == IpcService::kAppletFunctions && request.command == 130)) {  // GetGpuErrorDetectedSystemEvent
        const auto event = Open(IpcService::kIdleEvent);
        return IpcReply{.result = event.result, .copy_handle = event.handle};
    }
    if (service == IpcService::kAppletSelf && (request.command == 40 || request.command == 44)) {
        if (std::ranges::any_of(layers_, &Layer::allocated)) {
            return IpcReply{.result = kPreconditionViolation};
        }
        const bool separable = request.command == 44;  // CreateManagedDisplaySeparableLayer
        layers_[kManagedLayerId - 1].allocated = true;
        layers_[kRecordingLayerId - 1].allocated = separable;
        return IpcReply{.payload = {kManagedLayerId, 0, separable ? kRecordingLayerId : 0, 0},
                        .payload_words = separable ? 4u : 2u};
    }
    if (service == IpcService::kAppletProxy) {
        constexpr std::pair<std::uint32_t, IpcService> controllers[] = {
            {0, IpcService::kAppletCommon}, {1, IpcService::kAppletSelf}, {2, IpcService::kAppletWindow},
            {3, IpcService::kAppletAudio}, {4, IpcService::kAppletDisplay}, {11, IpcService::kAppletLibrary},
            {20, IpcService::kAppletFunctions}, {1000, IpcService::kAppletDebug},
        };
        const auto selected = std::ranges::find(controllers, request.command, [](const auto& item) { return item.first; });
        if (selected != std::end(controllers)) {
            return StageDomainObject(selected->second);
        }
    }
    if (service == IpcService::kAppletCommon) {
        switch (request.command) {
            case 0: {  // GetEventHandle
                const auto event = Open(IpcService::kAppletMessageEvent);
                return IpcReply{.result = event.result, .copy_handle = event.handle};
            }
            case 1:  // ReceiveMessage
                if (std::exchange(initial_focus_pending_, false)) {
                    return IpcReply{.payload = {kFocusStateChanged}, .payload_words = 1};
                }
                return IpcReply{.result = HorizonResult(128, 3)};
            case 5:  // GetOperationMode (handheld)
            case 6:  // GetPerformanceMode (normal)
                return IpcReply{.payload_words = 1};
            case 9:  // GetCurrentFocusState (in focus)
                return IpcReply{.payload = {1}, .payload_words = 1};
            case 900:  // SetRequestExitToLibraryAppletAtExecuteNextProgramEnabled (single process).
                return IpcReply{};
        }
    }
    if (service == IpcService::kAppletWindow) {
        if (request.command == 1) {  // GetAppletResourceUserId
            return IpcReply{.payload = {static_cast<std::uint32_t>(process_id_),
                                        static_cast<std::uint32_t>(process_id_ >> 32)}, .payload_words = 2};
        }
        if (request.command == 10) {  // AcquireForegroundRights
            return IpcReply{};
        }
    }
    if (service == IpcService::kAppletFunctions) {
        switch (request.command) {
            case 21:  // GetDesiredLanguage
                return IpcReply{.payload = {language_code_[0], language_code_[1]}, .payload_words = 2};
            case 40:  // NotifyRunning
                return IpcReply{.payload = {1}, .payload_words = 1};
            case 210: {  // Operation mode change event.
                const auto event = Open(IpcService::kIdleEvent);
                return IpcReply{.result = event.result, .copy_handle = event.handle};
            }
        }
    }
    return IpcReply{.result = kUnknownCommand};
}

Ipc::Layer* Ipc::FindLayer(std::uint64_t id) {
    return id > 0 && id <= layers_.size() && layers_[id - 1].allocated ? &layers_[id - 1] : nullptr;
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchDisplay(IpcService service, const IpcRequest& request) {
    const auto in = request.payload;
    const auto open = [&](IpcService kind) -> std::expected<IpcReply, std::uint32_t> {
        if (request.domain_object) {
            return StageDomainObject(kind);
        }
        const auto handle = Open(kind);
        return IpcReply{.result = handle.result, .move_handle = handle.handle};
    };
    const bool open_layer = IsViApplication(service) && request.command == 2020;
    if (request.sends_pid != open_layer) {
        return std::unexpected(kInvalidArgument);
    }
    if (!IsViApplication(service)) {
        const bool manager = service == IpcService::kViManagerRoot;
        const bool system = service == IpcService::kViSystemRoot;
        if (request.command != (manager ? 2u : system ? 1u : 0u)) {  // GetDisplayService
            return IpcReply{.result = kUnknownCommand};
        }
        if (in.size() != 1 || in[0] > (manager || system ? 1u : 0u)) {
            return std::unexpected(kInvalidArgument);
        }
        return open(manager ? IpcService::kViManagerApplication
                            : system ? IpcService::kViSystemApplication : IpcService::kViApplication);
    }
    switch (request.command) {
        case 100:  // GetRelayService
            if (!in.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            return open(IpcService::kBinder);
        case 101:  // GetSystemDisplayService
        case 102:  // GetManagerDisplayService
            if (service == IpcService::kViApplication ||
                (request.command == 102 && service != IpcService::kViManagerApplication)) {
                return IpcReply{.result = kUnknownCommand};
            }
            if (!in.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            return open(request.command == 101 ? IpcService::kViSystemDisplay : IpcService::kViManagerDisplay);
        case 1010:  // OpenDisplay
            if (in.size() != 16 || !IsDefaultDisplay(in)) {
                return IpcReply{.result = kTargetNotFound};
            }
            display_open_ = true;
            return IpcReply{.payload = {kDefaultDisplayId}, .payload_words = 2};
        case 1020:  // CloseDisplay
            if (!display_open_ || std::ranges::any_of(layers_, &Layer::open) || in.size() != 2 ||
                ReadU64(in, 0) != kDefaultDisplayId) {
                return std::unexpected(kInvalidArgument);
            }
            display_open_ = false;
            return IpcReply{};
        case 2020: {  // OpenLayer
            static constexpr std::array native_windows{NativeWindowParcel(kManagedLayerId), NativeWindowParcel(kRecordingLayerId)};
            if (!display_open_ || in.size() != 20 || !IsDefaultDisplay(in.first(16)) || ReadU64(in, 18) != process_id_ ||
                !request.Output() || request.Output()->size < sizeof(native_windows.front())) {
                return std::unexpected(kInvalidArgument);
            }
            const auto id = ReadU64(in, 16);
            auto* layer = FindLayer(id);
            if (!layer || layer->open) {
                return std::unexpected(kInvalidArgument);
            }
            layer->open = true;
            const auto& native_window = native_windows[id - 1];
            return IpcReply{.payload = {sizeof(native_window)}, .payload_words = 2,
                            .output = std::as_bytes(std::span(native_window))};
        }
        case 2021: {  // CloseLayer
            auto* layer = in.size() == 2 ? FindLayer(ReadU64(in, 0)) : nullptr;
            if (!layer || !layer->open || layer->connected || layer->references != decltype(layer->references){}) {
                return std::unexpected(kInvalidArgument);
            }
            *layer = {};
            return IpcReply{};
        }
        case 2101: {  // SetLayerScalingMode
            const auto* layer = in.size() == 4 ? FindLayer(ReadU64(in, 2)) : nullptr;
            if (!layer || !layer->open || in[0] > 4) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{};
        }
        case 5202: {  // GetDisplayVsyncEvent
            if (!display_open_ || in.size() != 2 || ReadU64(in, 0) != kDefaultDisplayId) {
                return std::unexpected(kInvalidArgument);
            }
            const auto event = Open(IpcService::kDisplayVsyncEvent);
            if (event.handle && vsync_deadline_ == std::chrono::steady_clock::time_point{}) {
                vsync_deadline_ = std::chrono::steady_clock::now() + kVsyncPeriod;
            }
            return IpcReply{.result = event.result, .copy_handle = event.handle};
        }
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchBinder(const IpcRequest& request, const GuestMemory& memory) {
    const auto in = request.payload;
    auto* layer = in.empty() ? nullptr : FindLayer(in[0]);
    if (request.sends_pid || !layer || !layer->open) {
        return std::unexpected(kInvalidArgument);
    }
    if (request.command == 1) {  // AdjustRefcount
        if (in.size() != 3 || in[2] >= layer->references.size()) {
            return std::unexpected(kInvalidArgument);
        }
        auto& count = layer->references[in[2]];
        if (in[1] == 1 && count != UINT32_MAX) {
            ++count;
        } else if (in[1] == UINT32_MAX && count != 0) {
            --count;
        } else {
            return std::unexpected(kInvalidArgument);
        }
        return IpcReply{};
    }
    if (request.command == 2) {  // GetNativeHandle
        if (in.size() != 2 || in[1] != 0xf) {
            return std::unexpected(kInvalidArgument);
        }
        const auto event = Open(IpcService::kIdleEvent);
        return IpcReply{.result = event.result, .copy_handle = event.handle};
    }
    if (request.command != 0) {  // TransactParcel
        return IpcReply{.result = kUnknownCommand};
    }
    if (in.size() != 3 || in[2] != 0 || !request.Output() || !request.send_pointer_words.empty() ||
        request.send_alias_words.size() != kMapAliasWords) {
        return std::unexpected(kInvalidArgument);
    }
    const auto input = DecodeMapAlias(request.send_alias_words.first<kMapAliasWords>());
    static constexpr std::array<std::uint32_t, 9> connected{20, 16, 0, 36, kHandheldWidth, kHandheldHeight, 0, 0, 0};
    if (in[1] == kBinderQueueBuffer) {
        if (!layer->connected || input.mode != kMapAliasNormal || request.Output()->size < sizeof(connected)) {
            return std::unexpected(kInvalidArgument);
        }
        const auto args = ReadProducerArguments(memory, input, ProducerCrops::Arguments{}.size());
        if (!args || !layer->crops.Queue(*args)) return std::unexpected(kInvalidArgument);
        return IpcReply{.output = std::as_bytes(std::span(connected))};
    }
    const bool connect = in[1] == kBinderConnect;
    if (!connect && in[1] != kBinderDisconnect) {
        return IpcReply{.result = kUnknownCommand};
    }
    static constexpr std::array<std::uint32_t, 5> disconnected{4, 16, 0, 20, 0};
    const auto output = connect ? std::as_bytes(std::span<const std::uint32_t>(connected))
                                : std::as_bytes(std::span<const std::uint32_t>(disconnected));
    if (layer->connected == connect || input.mode != kMapAliasNormal || request.Output()->size < output.size()) {
        return std::unexpected(kInvalidArgument);
    }
    const auto arguments = ReadProducerArguments(memory, input, connect ? 3 : 1);
    if (!arguments || (connect ? ((*arguments)[0] != 0 || (*arguments)[1] != kNativeWindowCpuApi || (*arguments)[2] > 1)
                              : (*arguments)[0] != kNativeWindowCpuApi)) {
        return std::unexpected(kInvalidArgument);
    }
    layer->crops = {};
    layer->connected = connect;
    return IpcReply{.output = output};
}

BiwaWindowCrop Ipc::ProducerCrop(std::uint32_t slot) const {
    const std::lock_guard lock(mutex_);
    // Only the managed display layer feeds native NVN presentation.
    const auto& layer = layers_[kManagedLayerId - 1];
    return layer.connected && slot < layer.crops.slots.size() ? layer.crops.slots[slot] : BiwaWindowCrop{};
}

std::uint32_t Ipc::MapHidMemory(GuestMemory& memory, std::uint64_t address, bool unmap) {
    const std::lock_guard lock(mutex_);
    if (unmap) {
        if (!hid_mappings_.contains(address) || !memory.Unmap(address, kHidSharedMemorySize, GuestMemoryType::kShared)) {
            return kInvalidCurrentMemory;
        }
        hid_mappings_.erase(address);
        return 0;
    }
    try {
        const NpadHoldState hold{.orientation = npad_hold_type_};
        std::vector<std::byte> snapshot(kNpadHoldOffset + sizeof(hold));
        if (npad_published_style_) {
            WriteNpad(std::span(snapshot).subspan(NpadOffset(npad_published_style_), kNpadPublishedSize),
                      npad_published_style_, npad_lifo_);
        }
        std::memcpy(snapshot.data() + kNpadHoldOffset, &hold, sizeof(hold));
        const auto [entry, inserted] = hid_mappings_.insert(address);
        if (!inserted) {
            return kInvalidCurrentMemory;
        }
        if (!memory.Map(address, kHidSharedMemorySize, GuestAccess::kRead, snapshot, GuestMemoryType::kShared)) {
            hid_mappings_.erase(entry);
            return kInvalidCurrentMemory;
        }
    } catch (const std::bad_alloc&) {
        return kOutOfMemory;
    }
    return 0;
}

bool Ipc::SampleNpad(GuestMemory& memory, std::uint64_t ticks, const BiwaPadState& pad) {
    const std::lock_guard lock(mutex_);
    const auto style = npad_published_style_;
    if (!style) return true;
    AppendNpad(npad_lifo_, style, ++npad_sample_number_, ticks, pad);
    // Publish each complete ring under the guest memory lock. A later mapping
    // receives the same history, including samples taken before it was opened.
    const auto bytes = std::as_bytes(std::span(&npad_lifo_, 1));
    const auto offset = style == kNpadHandheld ? kNpadHandheldLifo : kNpadFullKeyLifo;
    for (const auto base : hid_mappings_) {
        const auto address = base + NpadOffset(style);
        if (!memory.PublishShared(address + offset, bytes) ||
            !memory.PublishShared(address + kNpadSystemExtLifo, bytes)) return false;
    }
    return true;
}

bool Ipc::PublishNpad(GuestMemory& memory) {
    // Expose one controller, preferring the built-in pad in handheld mode.
    const bool handheld = (npad_styles_ & kNpadHandheld) && (npad_ids_ & kNpadHandheldIdBit);
    const bool full_key = !npad_full_key_detached_ && (npad_styles_ & kNpadFullKey) && (npad_ids_ & 1);
    const auto style = !npad_active_ ? 0u : handheld ? kNpadHandheld : full_key ? kNpadFullKey : 0u;
    if (style == npad_published_style_) {
        return true;
    }
    std::array<std::byte, kNpadPublishedSize> entry{};
    for (const auto base : hid_mappings_) {
        if (npad_published_style_ && !memory.PublishShared(base + NpadOffset(npad_published_style_), entry)) {
            return false;
        }
    }
    npad_lifo_ = {};
    if (style) {
        AppendNpad(npad_lifo_, style, ++npad_sample_number_, 0, {});
        WriteNpad(entry, style, npad_lifo_);
        for (const auto base : hid_mappings_) {
            if (!memory.PublishShared(base + NpadOffset(style), entry)) {
                return false;
            }
        }
    }
    // Signal only after every mapping reflects the connection change. Ordinary
    // samples and repeated style configuration must leave cleared events alone.
    for (const auto changed : {npad_published_style_, style}) {
        if (!changed) continue;
        if (auto signal = npad_style_events_[changed == kNpadHandheld ? 8 : 0].lock()) signal->Signal();
    }
    npad_published_style_ = style;
    return true;
}

const SharedFonts& Ipc::Fonts() const {
    return font_overrides_ ? *font_overrides_ : DefaultSharedFonts();
}

std::uint32_t Ipc::MapFontMemory(GuestMemory& memory, std::uint64_t address, bool unmap) {
    const std::lock_guard lock(mutex_);
    if (unmap) {
        if (!font_mappings_.contains(address) || !memory.Unmap(address, kFontSharedMemorySize, GuestMemoryType::kShared)) {
            return kInvalidCurrentMemory;
        }
        font_mappings_.erase(address);
        return 0;
    }
    try {
        const auto& fonts = Fonts();
        const auto [entry, inserted] = font_mappings_.insert(address);
        if (!inserted) {
            return kInvalidCurrentMemory;
        }
        if (!memory.Map(address, kFontSharedMemorySize, GuestAccess::kRead, fonts.image, GuestMemoryType::kShared)) {
            font_mappings_.erase(entry);
            return kInvalidCurrentMemory;
        }
    } catch (const std::bad_alloc&) {
        return kOutOfMemory;
    }
    return 0;
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchFonts(const IpcRequest& request, GuestMemory& memory) {
    const auto command = request.command;
    if (command > 5) {
        return IpcReply{.result = kUnknownCommand};
    }
    if (request.sends_pid) {
        return std::unexpected(kInvalidArgument);
    }
    if (command == 4) {  // GetSharedMemoryNativeHandle
        if (!request.payload.empty()) {
            return std::unexpected(kInvalidArgument);
        }
        const auto shared = Open(IpcService::kFontSharedMemory);
        return IpcReply{.result = shared.result, .copy_handle = shared.handle};
    }
    if (command == 5) {  // GetSharedFontInOrderOfPriority
        if (request.payload_bytes != sizeof(std::uint64_t) || request.receive_count != 3) {
            return std::unexpected(kInvalidArgument);
        }
        const auto& fonts = Fonts();
        const auto language = std::bit_cast<std::array<char, 8>>(ReadU64(request.payload, 0));
        const std::string_view code(language.data(), std::ranges::find(language, '\0'));
        std::array<std::uint32_t, kSharedFontCount> order{0, 1, 2, 3, 4, 5};
        if (code == "zh-CN" || code == "zh-Hans") {
            std::rotate(order.begin(), order.begin() + 1, order.begin() + 3);
        } else if (code == "zh-TW" || code == "zh-Hant") {
            std::rotate(order.begin(), order.begin() + 3, order.begin() + 4);
        } else if (code == "ko") {
            std::rotate(order.begin(), order.begin() + 4, order.begin() + 5);
        }
        auto count = static_cast<std::uint64_t>(order.size());
        for (const auto& buffer : request.receive_buffers) {
            count = std::min(count, buffer.size / sizeof(std::uint32_t));
        }
        std::array<std::uint32_t, kSharedFontCount> offsets{}, sizes{};
        for (std::size_t i = 0; i < count; ++i) {
            offsets[i] = fonts.entries[order[i]].offset;
            sizes[i] = fonts.entries[order[i]].size;
        }
        const std::array outputs{std::span(order), std::span(offsets), std::span(sizes)};
        for (std::size_t i = 0; i < outputs.size() && count != 0; ++i) {
            if (!memory.Write(request.receive_buffers[i].address, std::as_bytes(outputs[i].first(count)))) {
                return std::unexpected(kInvalidCurrentMemory);
            }
        }
        return IpcReply{.payload = {1, static_cast<std::uint32_t>(count)}, .payload_words = 2};
    }
    if (request.payload_bytes != sizeof(std::uint32_t) || request.payload[0] >= kSharedFontCount) {
        return std::unexpected(kInvalidArgument);
    }
    if (command == 0) {  // RequestLoad
        return IpcReply{};
    }
    if (command == 1) {  // GetLoadState
        return IpcReply{.payload = {1}, .payload_words = 1};
    }
    const auto& entry = Fonts().entries[request.payload[0]];
    return IpcReply{.payload = {command == 2 ? entry.size : entry.offset}, .payload_words = 1};
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchAudioOut(SessionObject &session, const IpcRequest &request,
                                                             GuestMemory &memory, IpcCall *call) {
    const auto command = request.command;
    const auto words = request.payload;
    const auto *output = request.Output();
    const auto invalid = std::unexpected(kInvalidArgument);
    const auto scalar = [](std::uint32_t value) { return IpcReply{.payload = {value}, .payload_words = 1}; };
    const auto changed = [&] {
        if (call) call->event_schedule_changed = true;
    };
    audio.Advance(AudioClock::now());
    if (session.service == IpcService::kAudioOutManager) {
        constexpr char name[0x100] = "DeviceOut";
        const bool opening = command == 1 || command == 3;
        if (!opening && command != 0 && command != 2) return IpcReply{.result = kUnknownCommand};
        if (!output || opening != request.sends_pid) return invalid;
        if (!opening && (!words.empty() || !request.copied_handles.empty())) return invalid;
        if (opening && (words.size() != 4 || request.copied_handles.size() != 1 ||
                        request.copied_handles[0] != kCurrentProcessHandle))
            return invalid;
        if (output->size < sizeof(name)) return opening ? IpcReply{.result = kInvalidSize} : scalar(0);
        if (!memory.Write(output->address, std::as_bytes(std::span(name))))
            return std::unexpected(kInvalidCurrentMemory);
        if (!opening) return scalar(1);
        const unsigned count = words[1] & 0xffff;
        if ((words[0] && words[0] != 48000) || (count && count != 1 && count != 2 && count != 6)) return invalid;
        auto out = std::make_shared<AudioOut>();
        out->channels = count ? count : 2;
        auto opened = Open(IpcService::kAudioOut);
        if (opened.handle) {
            audio.outputs.push_back(out);
            Find(opened.handle)->object->out = out;
        }
        return IpcReply{.result = opened.result,
                        .move_handle = opened.handle,
                        .payload = {48000, out->channels, 2, 1},
                        .payload_words = 4};
    }
    if (!session.out || request.sends_pid || !request.copied_handles.empty()) return invalid;
    auto &out = *session.out;
    const bool append = command == 3 || command == 7;
    if (words.size() != (append || command == 6 ? 2u : command == 12 ? 1u : 0u)) return invalid;
    if (append) {
        std::array<std::uint64_t, 5> descriptor{};
        std::uint64_t address = 0;
        if (request.send_alias_words.size() == kMapAliasWords) {
            const auto buffer = DecodeMapAlias(request.send_alias_words.first<kMapAliasWords>());
            if (buffer.size == sizeof(descriptor)) address = buffer.address;
        }
        if (!address && request.send_pointer_words.size() == kPointerWords) {
            const auto buffer = DecodePointer(request.send_pointer_words.first<kPointerWords>());
            if (buffer.size == sizeof(descriptor)) address = buffer.address;
        }
        if (!address || !memory.Read(address, std::as_writable_bytes(std::span(descriptor)))) return invalid;
        const auto [next, data, capacity, size, offset] = descriptor;
        const auto tag = ReadU64(words, 0);
        if (!data || !size || size % (2 * out.channels) || size > 4 * 1024 * 1024 || offset > capacity ||
            size > capacity - offset || data > UINT64_MAX - capacity ||
            out.pending.size() + out.released.size() >= 32 ||
            std::ranges::find(out.pending, tag, &AudioOut::Buffer::tag) != out.pending.end())
            return invalid;
        AudioOut::Buffer buffer{tag, std::vector<std::int16_t>(size / 2)};
        if (!memory.Read(data + offset, std::as_writable_bytes(std::span(buffer.samples))))
            return std::unexpected(kInvalidCurrentMemory);
        out.pending.push_back(std::move(buffer));
        changed();
        return IpcReply{};
    }
    switch (command) {
    case 0:
        return scalar(!out.running);
    case 1:
    case 2:
        out.running = command == 1;
        changed();
        return IpcReply{};
    case 4: {
        auto event = Open(IpcService::kAudioOutEvent);
        if (event.handle) Find(event.handle)->object->out_event = session.out;
        return IpcReply{.result = event.result, .copy_handle = event.handle};
    }
    case 5:
    case 8: {
        if (!output) return invalid;
        const auto count = std::min<std::size_t>(out.released.size(), output->size / 8);
        const std::vector<std::uint64_t> tags(out.released.begin(), out.released.begin() + count);
        if (count && !memory.Write(output->address, std::as_bytes(std::span(tags))))
            return std::unexpected(kInvalidCurrentMemory);
        out.released.erase(out.released.begin(), out.released.begin() + count);
        return scalar(count);
    }
    case 6:
        return scalar(std::ranges::find(out.pending, ReadU64(words, 0), &AudioOut::Buffer::tag) != out.pending.end());
    case 9:
        return scalar(out.pending.size());
    case 10:
        return IpcReply{.payload = {std::uint32_t(out.played), std::uint32_t(out.played >> 32)}, .payload_words = 2};
    case 11: {
        const bool flushed = !out.pending.empty();
        while (!out.pending.empty())
            out.Release();
        changed();
        return scalar(flushed);
    }
    case 12: {
        const auto volume = std::bit_cast<float>(words[0]);
        if (!std::isfinite(volume)) return invalid;
        out.volume = std::clamp(volume, 0.f, 128.f);
        return IpcReply{};
    }
    case 13:
        return scalar(std::bit_cast<unsigned>(out.volume));
    default:
        return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchAudioManager(
    const IpcRequest& request, const GuestMemory& memory) {
    if (request.command == 4) {  // GetAudioDeviceServiceWithRevisionInfo
        // u32 revision followed by a naturally aligned u64 applet resource user ID.
        if (request.sends_pid || request.payload.size() != 4) {
            return std::unexpected(kInvalidArgument);
        }
        if (request.domain_object) {
            return StageDomainObject(IpcService::kAudioDevice);
        }
        const auto opened = Open(IpcService::kAudioDevice);
        return IpcReply{.result = opened.result, .move_handle = opened.handle};
    }
    if (request.command != 0 && request.command != 1) {
        return IpcReply{.result = kUnknownCommand};
    }
    const bool opening = request.command == 0;
    constexpr std::size_t config_words = 13;
    if (request.payload.size() != (opening ? 18 : config_words) ||
        (!opening && (request.sends_pid || !request.copied_handles.empty()))) {
        return std::unexpected(kInvalidArgument);
    }
    const auto config = AudioRendererConfig::Parse(request.payload.first(config_words));
    if (!config) {
        return IpcReply{.result = config.error()};
    }
    const auto work = config->WorkSize();
    if (!opening) {
        return IpcReply{.payload = {static_cast<std::uint32_t>(work), static_cast<std::uint32_t>(work >> 32)},
                        .payload_words = 2};
    }
    if (request.domain_object) {
        return std::unexpected(kUnsupported);
    }
    if (!request.sends_pid || request.copied_handles.size() != 2 ||
        request.copied_handles[1] != kCurrentProcessHandle) {
        return std::unexpected(kInvalidArgument);
    }
    const auto* transfer = Find(request.copied_handles[0]);
    if (!transfer || !transfer->object || transfer->object->service != IpcService::kTransferMemory) {
        return std::unexpected(kResultInvalidHandle);
    }
    const auto size = ReadU64(request.payload, 14);
    if (size < work || size > transfer->object->transfer_size ||
        !memory.CanAccess(transfer->object->transfer_address, size, GuestAccess::kRead | GuestAccess::kWrite)) {
        return IpcReply{.result = HorizonResult(153, 2)};
    }
    try {
        auto renderer = std::make_shared<HeadlessAudioRenderer>(*config);
        const auto opened = Open(IpcService::kAudioRenderer);
        if (opened.handle) {
            audio.renderers.push_back(renderer);
            Find(opened.handle)->object->renderer = std::move(renderer);
        }
        return IpcReply{.result = opened.result, .move_handle = opened.handle};
    } catch (const std::bad_alloc&) {
        return std::unexpected(kOutOfMemory);
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchAudioDevice(const IpcRequest& request, GuestMemory& memory) {
    // The headless renderer exposes one logical TV output to the guest.
    constexpr char device_entry[0x100] = "AudioTvOutput";
    const auto command = request.command;
    if (request.sends_pid) {
        return std::unexpected(kInvalidArgument);
    }
    if (command == kListAudioDeviceNames) {
        const auto* output = request.Output();
        if (!request.payload.empty() || !output) {
            return std::unexpected(kInvalidArgument);
        }
        if (output->size < sizeof(device_entry)) {
            return IpcReply{.payload = {0}, .payload_words = 1};
        }
        if (!memory.Write(output->address, std::as_bytes(std::span(device_entry)))) {
            return std::unexpected(kInvalidCurrentMemory);
        }
        return IpcReply{.payload = {1}, .payload_words = 1};
    }
    if (command == kSetAudioDeviceVolume || command == kGetAudioDeviceVolume) {
        const bool set = command == kSetAudioDeviceVolume;
        if (request.payload.size() != static_cast<unsigned>(set) || request.send_alias_words.size() != kMapAliasWords) {
            return std::unexpected(kInvalidArgument);
        }
        for (auto words = request.send_pointer_words; !words.empty(); words = words.subspan(kPointerWords)) {
            if (DecodePointer(words.first<kPointerWords>()).size != 0) {
                return std::unexpected(kUnsupported);
            }
        }
        const auto input = DecodeMapAlias(request.send_alias_words.first<kMapAliasWords>());
        if (input.size != sizeof(device_entry) || input.mode != kMapAliasNormal) {
            return std::unexpected(kInvalidArgument);
        }
        std::array<char, std::char_traits<char>::length(device_entry) + 1> name{};
        if (!memory.Read(input.address, std::as_writable_bytes(std::span(name)))) {
            return std::unexpected(kInvalidCurrentMemory);
        }
        if (!std::ranges::equal(name, std::span(device_entry).first(name.size()))) {
            return IpcReply{.result = HorizonResult(153, 1)};
        }
        if (set) {
            const float volume = std::bit_cast<float>(request.payload[0]);
            if (!std::isfinite(volume)) {
                return std::unexpected(kInvalidArgument);
            }
            audio.Advance(AudioClock::now());
            audio.volume = std::clamp(volume, 0.0f, 128.0f);
            return IpcReply{};
        }
        return IpcReply{.payload = {std::bit_cast<std::uint32_t>(audio.volume)}, .payload_words = 1};
    }
    return IpcReply{.result = kUnknownCommand};
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchAudioRenderer(
    SessionObject& session, const IpcRequest& request, GuestMemory& memory, IpcCall* call) {
    if (!session.renderer) {
        return std::unexpected(kResultInvalidHandle);
    }
    const auto now = HeadlessAudioRenderer::Clock::now();
    audio.Advance(now);
    auto& renderer = *session.renderer;
    const auto command = request.command;
    const bool setter = command == 8 || command == 12;
    if (request.sends_pid || request.payload.size() != static_cast<unsigned>(setter)) {
        return std::unexpected(kInvalidArgument);
    }
    if (command <= 3) {
        const std::array values{renderer.config.sample_rate, renderer.config.sample_count, renderer.config.mix_buffers,
                                renderer.Running() ? 0u : 1u};
        return IpcReply{.payload = {values[command]}, .payload_words = 1};
    }
    if (command == 4 || command == 10) {
        if (request.receive_count != 2 || request.send_alias_words.size() != kMapAliasWords) {
            return std::unexpected(kInvalidArgument);
        }
        for (auto words = request.send_pointer_words; !words.empty(); words = words.subspan(kPointerWords)) {
            if (DecodePointer(words.first<kPointerWords>()).size != 0) {
                return std::unexpected(kUnsupported);
            }
        }
        const auto input = DecodeMapAlias(request.send_alias_words.first<kMapAliasWords>());
        constexpr auto max_update_bytes = 4 * 1024 * 1024;
        if (input.mode == kMapAliasInvalid || input.size > max_update_bytes || input.size < 0x40) {
            return std::unexpected(kInvalidArgument);
        }
        try {
            std::vector<std::byte> bytes(input.size);
            if (!memory.Read(input.address, bytes)) {
                return std::unexpected(kInvalidCurrentMemory);
            }
            const auto& output = request.receive_buffers[0];
            const auto reply = renderer.Update(memory, bytes, output.size, now);
            if (!reply) {
                return IpcReply{.result = reply.error()};
            }
            // Performance history is optional. Its status in the reply advertises zero bytes written.
            if (!memory.Write(output.address, *reply)) {
                return std::unexpected(kInvalidCurrentMemory);
            }
            return IpcReply{};
        } catch (const std::bad_alloc&) {
            return std::unexpected(kOutOfMemory);
        }
    }
    if (command == 5 || command == 6) {
        if (command == 5) {
            renderer.Start(audio.Next() - kAudioPeriod);
        } else {
            renderer.Stop(now);
        }
        if (call) {
            call->event_schedule_changed = true;
        }
        return IpcReply{};
    }
    if (command == 7) {
        const auto event = Open(IpcService::kAudioRendererEvent);
        if (event.handle) {
            Find(event.handle)->object->renderer_event = session.renderer;
        }
        return IpcReply{.result = event.result, .copy_handle = event.handle};
    }
    switch (command) {
        case 8:
            if (request.payload[0] == 0 || request.payload[0] > 100) {
                return std::unexpected(kInvalidArgument);
            }
            renderer.time_limit = request.payload[0];
            return IpcReply{};
        case 9:
            return IpcReply{.payload = {renderer.time_limit}, .payload_words = 1};
        case 12: {
            const auto value = std::bit_cast<float>(request.payload[0]);
            if (!(value >= 0 && value <= 2)) {
                return std::unexpected(kInvalidArgument);
            }
            renderer.voice_drop = value;
            return IpcReply{};
        }
        case 13:
            return IpcReply{.payload = {std::bit_cast<std::uint32_t>(renderer.voice_drop)}, .payload_words = 1};
        default:
            return IpcReply{.result = kUnknownCommand};
    }
}

std::expected<IpcReply, std::uint32_t> Ipc::DispatchHid(const IpcRequest& request, GuestMemory& memory) {
    switch (request.command) {
        case 200:  // GetVibrationDeviceInfo
            if (request.sends_pid || request.payload_bytes != 4 || !IsVibrationHandle(request.payload[0])) {
                return std::unexpected(kInvalidArgument);
            }
            // Linear resonant actuator, left (1) or right (2).
            return IpcReply{.payload = {1, 1 + (request.payload[0] >> 16)}, .payload_words = 2};
        case 203: {  // CreateActiveVibrationDeviceList
            if (request.sends_pid || request.payload_bytes) {
                return std::unexpected(kInvalidArgument);
            }
            if (request.domain_object) {
                return StageDomainObject(IpcService::kVibrationList);
            }
            const auto list = Open(IpcService::kVibrationList);
            return IpcReply{.result = list.result, .move_handle = list.handle};
        }
        case 0:  // CreateAppletResource
        case 101:  // GetSupportedNpadStyleSet
        case kSetSupportedNpadIds:
        case kSendVibrationValues:
        case 120:  // SetNpadJoyHoldType
        case 121: {  // GetNpadJoyHoldType
            // The vibration batch supplies its applet ID in the payload without a HIPC PID descriptor.
            const bool expects_pid = request.command != kSendVibrationValues;
            if (request.sends_pid != expects_pid || request.payload_bytes != (request.command == 120 ? 16 : 8)) {
                return std::unexpected(kInvalidArgument);
            }
            if (ReadU64(request.payload, 0) != process_id_) {
                return IpcReply{.result = kInvalidClient};
            }
            break;
        }
        case 100:  // SetSupportedNpadStyleSet
        case 106:  // AcquireNpadStyleSetUpdateEventHandle
        case 107:  // DisconnectNpad
        case 109:  // ActivateNpadWithRevision
        case 124:  // SetNpadJoyAssignmentModeDual
            if (!request.sends_pid || request.payload_bytes != (request.command == 106 ? 24 : 16)) {
                return std::unexpected(kInvalidArgument);
            }
            if (ReadU64(request.payload, 2) != process_id_) {
                return IpcReply{.result = kInvalidClient};
            }
            break;
        default:
            return IpcReply{.result = kUnknownCommand};
    }
    switch (request.command) {
        case 0: {
            if (request.domain_object) {
                return StageDomainObject(IpcService::kHidResource);
            }
            const auto resource = Open(IpcService::kHidResource);
            return IpcReply{.result = resource.result, .move_handle = resource.handle};
        }
        case 100:
            npad_styles_ = request.payload[0];
            break;
        case 101:
            return IpcReply{.payload = {npad_styles_}, .payload_words = 1};
        case kSendVibrationValues: {
            const auto pointers = request.send_pointer_words;
            if (!request.send_alias_words.empty() || pointers.size() != 2 * kPointerWords) {
                return std::unexpected(kInvalidArgument);
            }
            const auto handles = DecodePointer(pointers.first<kPointerWords>());
            const auto values = DecodePointer(pointers.last<kPointerWords>());
            constexpr auto handle_size = sizeof(std::uint32_t);
            constexpr auto value_size = 4 * sizeof(float);  // Amplitude and frequency for two bands.
            if (handles.index != 0 || values.index != 1 || handles.size % handle_size ||
                values.size != (handles.size / handle_size) * value_size) {
                return std::unexpected(kInvalidArgument);
            }
            // CheckSendBuffers validated both ranges. A headless sink only consumes the routing information.
            for (std::size_t offset = 0; offset < handles.size; offset += handle_size) {
                std::uint32_t handle{};
                if (!memory.Read(handles.address + offset, std::as_writable_bytes(std::span(&handle, 1)))) {
                    return std::unexpected(kInvalidCurrentMemory);
                }
                if (!IsVibrationHandle(handle)) {
                    return std::unexpected(kInvalidArgument);
                }
            }
            return IpcReply{};
        }
        case kSetSupportedNpadIds: {
            if (!request.send_alias_words.empty() || request.send_pointer_words.size() != kPointerWords) {
                return std::unexpected(kInvalidArgument);
            }
            const auto input = DecodePointer(request.send_pointer_words.first<kPointerWords>());
            std::array<std::uint32_t, 10> ids{};
            if (input.index != 0 || input.size % sizeof(ids[0]) != 0 || input.size > sizeof(ids)) {
                return std::unexpected(kInvalidArgument);
            }
            const auto provided = std::span(ids).first(input.size / sizeof(ids[0]));
            if (!provided.empty() && !memory.Read(input.address, std::as_writable_bytes(provided))) {
                return std::unexpected(kInvalidCurrentMemory);
            }
            if (!std::ranges::all_of(provided, IsNpadId)) {
                return std::unexpected(kInvalidArgument);
            }
            npad_ids_ = 0;
            for (const auto id : provided) {
                if (id <= 7 || id == kNpadHandheldId) {
                    npad_ids_ |= id == kNpadHandheldId ? kNpadHandheldIdBit : 1u << id;
                }
            }
            break;
        }
        case 106: {
            if (!IsNpadId(request.payload[0])) {
                return std::unexpected(kInvalidArgument);
            }
            const auto id = request.payload[0];
            auto& slot = npad_style_events_[id == kNpadHandheldId ? 8 : id == 0x10 ? 9 : id];
            auto signal = slot.lock();
            if (!signal) signal = std::make_shared<ManualResetEvent>(true);  // Report the initial style once.
            const auto event = Open(IpcService::kManualResetEvent);
            if (event.handle) {
                slot = signal;
                Find(event.handle)->object->event_signal = std::move(signal);
            }
            return IpcReply{.result = event.result, .copy_handle = event.handle};
        }
        case 107: {
            const auto id = request.payload[0];
            if (!IsNpadId(id)) return std::unexpected(kInvalidArgument);
            // The SDK disconnects wireless pads when switching to handheld.
            // Empty slots and the built-in controllers on the rails stay as-is.
            if (id == 0 && npad_published_style_ == kNpadFullKey) npad_full_key_detached_ = true;
            break;
        }
        case 109:
            npad_full_key_detached_ = false;
            npad_active_ = true;
            break;
        case 120: {
            const auto orientation = ReadU64(request.payload, 2);
            if (orientation > 1) {
                return std::unexpected(kInvalidArgument);
            }
            const NpadHoldState hold{.orientation = static_cast<std::uint32_t>(orientation)};
            const auto bytes = std::as_bytes(std::span(&hold, 1));
            for (const auto base : hid_mappings_) {
                if (!memory.PublishShared(base + kNpadHoldOffset, bytes)) {
                    return std::unexpected(kInvalidCurrentMemory);
                }
            }
            npad_hold_type_ = hold.orientation;
            return IpcReply{};
        }
        case 121:
            return IpcReply{.payload = {npad_hold_type_}, .payload_words = 2};
        case 124:
            // The neutral controller uses dual assignment mode.
            if (!IsNpadId(request.payload[0])) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{};
        default:
            return IpcReply{.result = kUnknownCommand};
    }
    if (!PublishNpad(memory)) {
        return std::unexpected(kInvalidCurrentMemory);
    }
    return IpcReply{};
}

std::expected<IpcReply, std::uint32_t> Ipc::Dispatch(SessionObject& session, const IpcRequest& request,
                                                    GuestMemory& memory, std::uint64_t address,
                                                    std::unique_lock<std::mutex>& lock, IpcCall* call) {
    if (request.type == IpcRequestType::kControl) {
        if (!request.copied_handles.empty()) {
            return std::unexpected(kUnsupported);
        }
        return DispatchControl(session, request);
    }
    auto service = session.service;
    const DomainObject* object = nullptr;
    const auto* save_object = &session.save;
    if (request.domain_object) {
        object = FindDomainObject(session.id, *request.domain_object);
        if (!object) {
            return IpcReply{.result = kTargetNotFound};
        }
        if (request.type == IpcRequestType::kCloseObject) {
            return IpcReply{};
        }
        service = object->service;
        save_object = &object->save;
    }
    if (request.input_object && !(service == IpcService::kLibraryApplet && request.command == 100)) {
        return std::unexpected(kUnsupported);
    }
    const bool audio_out = service == IpcService::kAudioOutManager || service == IpcService::kAudioOut;
    if (!request.copied_handles.empty() && !audio_out &&
        ((service != IpcService::kAppletRoot && service != IpcService::kAudioRendererManager) || request.command != 0)) {
        return std::unexpected(kUnsupported);
    }
    if (const auto result = CheckSendBuffers(memory, request); result != 0) {
        return std::unexpected(result);
    }
    const bool audio_update = service == IpcService::kAudioRenderer && (request.command == 4 || request.command == 10);
    const bool audio_device_volume = service == IpcService::kAudioDevice &&
                                     (request.command == kSetAudioDeviceVolume || request.command == kGetAudioDeviceVolume);
    const bool play_report = service == IpcService::kPlayReport && request.command >= 10100 && request.command <= 10105;
    const bool save_send = service == IpcService::kSaveFilesystem || service == IpcService::kSaveFile;
    if ((!request.send_pointer_words.empty() || !request.send_alias_words.empty()) && !audio_update && !audio_out && !save_send &&
        !audio_device_volume && !play_report && !(service == IpcService::kAppletStorageAccessor && request.command == 10) &&
        !(service == IpcService::kFilesystem && IsContentPathCommand(request.command)) &&
        !(service == IpcService::kHid && (request.command == kSetSupportedNpadIds ||
                                         request.command == kSendVibrationValues)) &&
        !(service == IpcService::kBinder && request.command == 0)) {
        return std::unexpected(kUnsupported);
    }
    const bool font_list = service == IpcService::kPlatformFonts && request.command == 5;
    if (request.receive_count > 1 && !font_list && !audio_update) {
        return std::unexpected(kUnsupported);
    }
    for (std::size_t i = 0; i < request.receive_count; ++i) {
        const auto* output = &request.receive_buffers[i];
        const bool settings_receive = service == IpcService::kSettings &&
                                      request.command == kGetAvailableLanguageCodes2 &&
                                      output->mode == kMapAliasNormal;
        const bool storage_receive = service == IpcService::kStorage && request.command == kStorageRead;
        const bool save_receive = (service == IpcService::kSaveFile || service == IpcService::kSaveDirectory) &&
                                  request.command == 0;
        const bool applet_receive = service == IpcService::kAppletStorageAccessor && request.command == 11 &&
                                    output->mode == kMapAliasNormal;
        const bool display_receive = ((IsViApplication(service) && request.command == 2020) ||
                                      (service == IpcService::kBinder && request.command == 0)) &&
                                     output->mode == kMapAliasNormal;
        const bool font_receive = font_list && output->mode == kMapAliasNormal;
        const bool audio_device_receive = service == IpcService::kAudioDevice &&
                                          request.command == kListAudioDeviceNames && output->mode == kMapAliasNormal;
        if (!settings_receive && !storage_receive && !save_receive && !applet_receive && !display_receive && !font_receive &&
            !audio_device_receive && !audio_update && !audio_out) {
            return std::unexpected(kUnsupported);
        }
        if (output->size != 0 &&
            (output->size > std::numeric_limits<std::size_t>::max() ||
             !memory.CanAccess(output->address, static_cast<std::size_t>(output->size), GuestAccess::kWrite) ||
             (output->address < address + sizeof(CommandBuffer) && address < output->address + output->size))) {
            return std::unexpected(kInvalidCurrentMemory);
        }
        for (const auto& prior : std::span(request.receive_buffers).first(i)) {
            if (output->size && prior.size && prior.address < output->address + output->size &&
                output->address < prior.address + prior.size) {
                return std::unexpected(kInvalidArgument);
            }
        }
    }
    switch (service) {
        case IpcService::kSettings:
            return DispatchSettings(request);
        case IpcService::kFilesystem:
            return DispatchFilesystem(session, request, memory);
        case IpcService::kSaveFilesystem:
        case IpcService::kSaveFile:
        case IpcService::kSaveDirectory:
            return DispatchSave(service, *save_object, request, memory);
        case IpcService::kStorage:
            // The pinned storage and parsed request outlive the session lookup. Host I/O can block here.
            lock.unlock();
            return DispatchStorage(request, memory, call);
        case IpcService::kTime:
        case IpcService::kSystemClock:
        case IpcService::kSteadyClock:
        case IpcService::kTimeZone:
            return DispatchTime(service, request);
        case IpcService::kPlayReport: {
            // The SDK's three SaveReport pairs pass an applet ID and, on odd
            // commands, a user ID. CheckSendBuffers already verified both ranges.
            // Acknowledge locally without reading, storing or transmitting telemetry.
            if (!play_report) return IpcReply{.result = kUnknownCommand};
            const auto bytes = request.command % 2 ? 24u : 8u;
            if (!request.sends_pid || request.payload_bytes != bytes ||
                request.send_pointer_words.size() != kPointerWords || request.send_alias_words.size() != kMapAliasWords) {
                return std::unexpected(kInvalidArgument);
            }
            const auto room = DecodePointer(request.send_pointer_words.first<kPointerWords>());
            const auto report = DecodeMapAlias(request.send_alias_words.first<kMapAliasWords>());
            if (room.index || !room.size || !report.size || report.mode != kMapAliasNormal) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{};
        }
        case IpcService::kMultimedia: {
            // mm:u arbitrates clock requests. There is no host clock transition
            // to wait for. Each request retains its own guest rate until finalized.
            if (request.command < 4 || request.command > 7) return IpcReply{.result = kUnknownCommand};
            const auto bytes = request.command == 4 || request.command == 6 ? 12u : 4u;
            if (request.sends_pid || request.payload_bytes != bytes) return std::unexpected(kInvalidArgument);
            auto& rates = session.decoder_rates;
            const auto key = request.payload[0];
            if (request.command == 4) {  // Initialize, NVDEC with the SDK's default request settings.
                if (key != 5 || request.payload[1] != 8 || request.payload[2] != 0) {
                    return std::unexpected(kUnsupported);
                }
                if (!next_media_request_ || next_media_request_ == UINT32_MAX) return IpcReply{.result = kOutOfHandles};
                const auto id = next_media_request_++;
                rates.emplace(id, 0);
                return IpcReply{.payload = {id}, .payload_words = 1};
            }
            const auto rate = rates.find(key);
            if (rate == rates.end()) return std::unexpected(kInvalidArgument);
            if (request.command == 5) {  // Finalize
                rates.erase(rate);
            } else if (request.command == 6) {  // SetAndWait, immediate even with a zero timeout.
                rate->second = request.payload[1];
            } else {  // Get
                return IpcReply{.payload = {rate->second}, .payload_words = 1};
            }
            return IpcReply{};
        }
        case IpcService::kApm:
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            if (request.command == 0) {  // OpenSession
                if (request.domain_object) {
                    return StageDomainObject(IpcService::kApmSession);
                }
                const auto opened = Open(IpcService::kApmSession);
                return IpcReply{.result = opened.result, .move_handle = opened.handle};
            }
            if (request.command == 1) {  // GetPerformanceMode, normal on the headless backend.
                return IpcReply{.payload_words = 1};
            }
            return IpcReply{.result = kUnknownCommand};
        case IpcService::kApmSession: {
            if (request.command > 1) {
                return IpcReply{.result = kUnknownCommand};
            }
            const bool set = request.command == 0;
            if (request.sends_pid || request.payload_bytes != (set ? 8u : 4u) ||
                request.payload[0] >= performance_configurations_.size()) {
                return std::unexpected(kInvalidArgument);
            }
            auto& configuration = performance_configurations_[request.payload[0]];
            if (set) {  // SetPerformanceConfiguration
                constexpr std::array valid{0x10000u, 0x10001u, 0x10002u, 0x20000u, 0x20001u, 0x20002u, 0x20003u,
                                           0x20004u, 0x20005u, 0x20006u, 0x92220007u, 0x92220008u, 0x92220009u,
                                           0x9222000au, 0x9222000bu, 0x9222000cu};
                if (std::ranges::find(valid, request.payload[1]) == valid.end()) {
                    return std::unexpected(kInvalidArgument);
                }
                configuration = request.payload[1];
                return IpcReply{};
            }
            return IpcReply{.payload = {configuration}, .payload_words = 1};
        }
        case IpcService::kAppletRoot:
        case IpcService::kAppletProxy:
        case IpcService::kAppletFunctions:
        case IpcService::kAppletLibrary:
        case IpcService::kAppletCommon:
        case IpcService::kAppletSelf:
        case IpcService::kAppletWindow:
        case IpcService::kAppletAudio:
        case IpcService::kAppletDisplay:
        case IpcService::kAppletDebug:
        case IpcService::kAppletStorage:
        case IpcService::kAppletStorageAccessor:
        case IpcService::kLibraryApplet:
            if (!object) {
                return IpcReply{.result = kTargetNotDomain};
            }
            return DispatchApplet(*object, request, memory, call);
        case IpcService::kHid: {
            const auto previous = npad_published_style_;
            auto reply = DispatchHid(request, memory);
            if (call && previous != npad_published_style_) call->event_schedule_changed = true;
            return reply;
        }
        case IpcService::kPlatformFonts:
            return DispatchFonts(request, memory);
        case IpcService::kAudioOutManager:
        case IpcService::kAudioOut:
            return DispatchAudioOut(session, request, memory, call);
        case IpcService::kAudioRendererManager:
            return DispatchAudioManager(request, memory);
        case IpcService::kAudioRenderer:
            return DispatchAudioRenderer(session, request, memory, call);
        case IpcService::kAudioDevice:
            return DispatchAudioDevice(request, memory);
        case IpcService::kVibrationList:
            if (request.command != 0) {  // ActivateVibrationDevice
                return IpcReply{.result = kUnknownCommand};
            }
            if (request.sends_pid || request.payload_bytes != 4 || !IsVibrationHandle(request.payload[0])) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{};  // The headless pad has no host actuator to power on.
        case IpcService::kHidResource: {
            if (request.command != 0) {  // GetSharedMemoryHandle
                return IpcReply{.result = kUnknownCommand};
            }
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            const auto shared = Open(IpcService::kHidSharedMemory);
            return IpcReply{.result = shared.result, .copy_handle = shared.handle};
        }
        case IpcService::kHidSharedMemory:
        case IpcService::kTimeSharedMemory:
        case IpcService::kFontSharedMemory:
        case IpcService::kIdleEvent:
        case IpcService::kAppletMessageEvent:
        case IpcService::kManualResetEvent:
        case IpcService::kAppletLaunchableEvent:
        case IpcService::kDisplayVsyncEvent:
        case IpcService::kAudioOutEvent:
        case IpcService::kAudioRendererEvent:
        case IpcService::kTransferMemory:
            return std::unexpected(kResultInvalidHandle);
        case IpcService::kViRoot:
        case IpcService::kViManagerRoot:
        case IpcService::kViSystemRoot:
        case IpcService::kViApplication:
        case IpcService::kViManagerApplication:
        case IpcService::kViSystemApplication:
            return DispatchDisplay(service, request);
        case IpcService::kViManagerDisplay:
        case IpcService::kViSystemDisplay:
            return IpcReply{.result = kUnknownCommand};
        case IpcService::kBinder:
            return DispatchBinder(request, memory);
        case IpcService::kLogService: {
            if (request.command != 0) {  // OpenLogger
                return IpcReply{.result = kUnknownCommand};
            }
            if (!request.sends_pid || request.payload_bytes != sizeof(std::uint64_t)) {
                return std::unexpected(kInvalidArgument);
            }
            if (request.domain_object) {
                return StageDomainObject(IpcService::kLogger);
            }
            const auto logger = Open(IpcService::kLogger);
            return IpcReply{.result = logger.result, .move_handle = logger.handle};
        }
        case IpcService::kLogger:
        case IpcService::kErrorContext:
        case IpcService::kAccountManager:
            return IpcReply{.result = kUnknownCommand};
        case IpcService::kAddOnContent:
            if (request.command != 50) {  // CheckAddOnContentMountStatus
                return IpcReply{.result = kUnknownCommand};
            }
            if (!request.sends_pid || request.payload_bytes != sizeof(std::uint64_t)) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{};  // No add-on content is mounted for the process.
        case IpcService::kAccount:
            switch (request.command) {
                case 101: {  // GetBaasAccountManagerForApplication
                    if (request.sends_pid || request.payload_bytes != sizeof(kLocalUserId) ||
                        ReadU64(request.payload, 0) != kLocalUserId[0] || ReadU64(request.payload, 2) != kLocalUserId[1]) {
                        return std::unexpected(kInvalidArgument);
                    }
                    if (request.domain_object) {
                        return StageDomainObject(IpcService::kAccountManager);
                    }
                    const auto manager = Open(IpcService::kAccountManager);
                    return IpcReply{.result = manager.result, .move_handle = manager.handle};
                }
                case 150:  // IsUserAccountSwitchLocked
                    if (request.sends_pid || !request.payload.empty()) {
                        return std::unexpected(kInvalidArgument);
                    }
                    return IpcReply{.payload_words = 1};
                case 160:  // InitializeApplicationInfo
                    if (!request.sends_pid || request.payload_bytes != sizeof(std::uint64_t)) {
                        return std::unexpected(kInvalidArgument);
                    }
                    return IpcReply{};
                default:
                    return IpcReply{.result = kUnknownCommand};
            }
        case IpcService::kParentalControlFactory: {
            if (request.command != 1) {  // CreateServiceWithoutInitialize
                return IpcReply{.result = kUnknownCommand};
            }
            if (!request.sends_pid || request.payload_bytes != sizeof(std::uint64_t)) {
                return std::unexpected(kInvalidArgument);
            }
            if (request.domain_object) {
                return StageDomainObject(IpcService::kParentalControl);
            }
            const auto service = Open(IpcService::kParentalControl);
            return IpcReply{.result = service.result, .move_handle = service.handle};
        }
        case IpcService::kParentalControl:
            if (request.command != 1) {  // Initialize
                return IpcReply{.result = kUnknownCommand};
            }
            if (request.sends_pid || !request.payload.empty()) {
                return std::unexpected(kInvalidArgument);
            }
            return IpcReply{};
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
            constexpr std::uint64_t kPlayReportName = 0x753a6f70657270;  // "prepo:u"
            constexpr std::uint64_t kMultimediaName = 0x753a6d6d;  // "mm:u"
            constexpr std::uint64_t kApmName = 0x006d7061;  // "apm"
            constexpr auto kAppletName = UINT64_C(0x454f74656c707061);  // "appletOE"
            constexpr std::uint64_t kHidName = 0x00646968;  // "hid"
            constexpr std::uint64_t kViName = 0x753a6976;  // "vi:u"
            constexpr std::uint64_t kViManagerName = 0x6d3a6976;  // "vi:m"
            constexpr std::uint64_t kViSystemName = 0x733a6976;  // "vi:s"
            constexpr std::uint64_t kLmName = 0x6d6c;  // "lm"
            constexpr auto kAocName = UINT64_C(0x753a636f61);  // "aoc:u"
            constexpr auto kEctxName = UINT64_C(0x77613a78746365);  // "ectx:aw"
            constexpr std::uint64_t kPctlName = 0x6c746370;  // "pctl"
            constexpr std::uint64_t kAccountName = 0x30753a636361;  // "acc:u0"
            constexpr std::uint64_t kPlatformFontsName = 0x753a6c70;  // "pl:u"
            constexpr auto kAudioRendererName = UINT64_C(0x753a6e6572647561);  // "audren:u"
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
                case kPlayReportName:
                    connection = Open(IpcService::kPlayReport);
                    break;
                case kMultimediaName:
                    connection = Open(IpcService::kMultimedia);
                    break;
                case kApmName:
                    connection = Open(IpcService::kApm);
                    break;
                case kAppletName:
                    connection = Open(IpcService::kAppletRoot);
                    break;
                case kHidName:
                    connection = Open(IpcService::kHid);
                    break;
                case kViName:
                    connection = Open(IpcService::kViRoot);
                    break;
                case kViManagerName:
                    connection = Open(IpcService::kViManagerRoot);
                    break;
                case kViSystemName:
                    connection = Open(IpcService::kViSystemRoot);
                    break;
                case kLmName:
                    connection = Open(IpcService::kLogService);
                    break;
                case kAocName:
                    connection = Open(IpcService::kAddOnContent);
                    break;
                case kEctxName:
                    connection = Open(IpcService::kErrorContext);
                    break;
                case kPctlName:
                    connection = Open(IpcService::kParentalControlFactory);
                    break;
                case kAccountName:
                    connection = Open(IpcService::kAccount);
                    break;
                case kPlatformFontsName:
                    connection = Open(IpcService::kPlatformFonts);
                    break;
                case UINT64_C(0x753a74756f647561):  // "audout:u"
                    connection = Open(IpcService::kAudioOutManager);
                    break;
                case kAudioRendererName:
                    connection = Open(IpcService::kAudioRendererManager);
                    break;
                case UINT64_C(0x733a6c746370):  // "pctl:s"
                case UINT64_C(0x613a6c746370):  // "pctl:a"
                case UINT64_C(0x723a6c746370):  // "pctl:r"
                    return IpcReply{.result = HorizonResult(21, 8)};  // SM permission denied for a guest application.
                default:
                    return IpcReply{.result = kServiceNotRegistered};
            }
            return IpcReply{.result = connection.result, .move_handle = connection.handle};
        }
        default:
            return IpcReply{.result = request.protocol == IpcProtocol::kTipc ? kTipcInvalidMethod : kUnknownCommand};
    }
}

std::uint32_t Ipc::SendSyncRequest(GuestMemory& memory, std::uint32_t handle, std::uint64_t address, IpcCall* call) {
    if (call) {
        *call = {};
    }
    std::unique_lock lock(mutex_);
    auto* const transport = Find(handle);
    if (!transport) {
        return kResultInvalidHandle;
    }
    auto* const session = transport->object;
    if (!session) {
        return kSessionClosed;
    }
    if (session->service == IpcService::kIdleEvent || session->service == IpcService::kAppletMessageEvent ||
        session->service == IpcService::kAppletLaunchableEvent || session->service == IpcService::kManualResetEvent ||
        session->service == IpcService::kDisplayVsyncEvent ||
        session->service == IpcService::kAudioRendererEvent || session->service == IpcService::kAudioOutEvent ||
        session->service == IpcService::kTransferMemory ||
        IsSharedMemory(session->service)) {
        return kResultInvalidHandle;
    }
    if (call) {
        call->service = ServiceName(session->service);
    }
    CommandBuffer buffer;
    if (!memory.CanAccess(address, sizeof(buffer), GuestAccess::kWrite) ||
        !memory.Read(address, std::as_writable_bytes(std::span(buffer)))) {
        return kResultInvalidPointer;
    }
    const auto request = ParseRequest(buffer, session->domain, call);
    auto service = session->service;
    if (call && call->domain_object) {
        if (const auto* object = FindDomainObject(session->id, *call->domain_object)) {
            service = object->service;
            call->service = ServiceName(service);
        }
    }
    if (!request) {
        return request.error();
    }
    if (request->protocol == IpcProtocol::kTipc && session->service != IpcService::kManager) {
        return kUnsupported;
    }
    if (call) {
        if (service == IpcService::kManager && request->type == IpcRequestType::kRequest &&
            request->command == 1 && request->payload.size() == 2) {
            std::memcpy(call->requested_service.data(), request->payload.data(), call->requested_service.size());
        }
        if (service == IpcService::kBinder && request->command == 0 && request->payload.size() >= 2) {
            call->binder_transaction = request->payload[1];
        }
    }
    if (request->type == IpcRequestType::kClose) {
        Detach(*transport);
        return kSessionClosed;
    }
    auto reply = Dispatch(*session, *request, memory, address, lock, call);
    if (!reply) {
        return reply.error();
    }
    if (call) {
        call->result = reply->result;
    }
    if (!lock.owns_lock()) {
        // A storage reply contains no handle or domain changes.
        return WriteReply(memory, address, *request, *reply) ? 0 : kResultInvalidPointer;
    }
    if (!WriteReply(memory, address, *request, *reply)) {
        if (reply->move_handle != 0) {
            (void)CloseLocked(reply->move_handle);
        }
        if (reply->copy_handle != 0) {
            (void)CloseLocked(reply->copy_handle);
        }
        return kResultInvalidPointer;
    }
    session->registered = reply->registration.value_or(session->registered);
    if (const auto& object = reply->new_object) {
        objects_[object->slot] = DomainObject{.id = object->id, .owner = session->id, .service = object->service,
                                             .save = std::move(reply->new_save), .storage = std::move(reply->storage),
                                             .applet = std::move(reply->applet)};
        if (request->type == IpcRequestType::kControl && request->command == kConvertCurrentObjectToDomain) {
            session->save = {};
        }
        ++next_domain_id_;
        session->domain = true;
        if (reply->consume_launch_parameter) {
            preselected_user_pending_ = false;
        }
    }
    if (request->type == IpcRequestType::kCloseObject && reply->result == 0) {
        *FindDomainObject(session->id, *request->domain_object) = {};
    }
    return 0;
}

}  // namespace biwa::runtime
