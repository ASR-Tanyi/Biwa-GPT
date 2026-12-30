// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <semaphore>
#include <span>
#include <thread>
#include <sstream>
#include <string_view>

#include <nlohmann/json.hpp>

#include "biwa/core/file.h"
#include "biwa/nx/romfs_capture.h"
#include "biwa/runtime/boot.h"
#include "producer.h"
#include "shared_fonts.h"
#include "support/romfs_builder.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

constexpr std::uint16_t kCloseHandle = 0x16;
constexpr std::uint16_t kConnectToNamedPort = 0x1f;
constexpr std::uint16_t kSendSyncRequest = 0x21;
constexpr std::uint16_t kGetThreadId = 0x25;
constexpr std::uint32_t kSfci = 0x49434653;
constexpr std::uint32_t kSfco = 0x4f434653;
constexpr auto kHighRomfsOffset = UINT64_C(0x100000000);

class LargeRomfs final : public biwa::nx::Storage {
   public:
    explicit LargeRomfs(biwa::nx::StoragePtr sample) : sample_(std::move(sample)) {}

    std::uint64_t Size() const override { return UINT64_C(6) << 30; }

    biwa::Status Read(std::uint64_t offset, std::span<std::byte> out) const override {
        BIWA_RETURN_IF_ERROR(CheckRead(offset, out.size()));
        return sample_->Read(offset % kHighRomfsOffset, out);
    }

   private:
    biwa::nx::StoragePtr sample_;
};

constexpr std::array<std::uint32_t, 15> kRegister{4, 0x8000000a, 1, 0xdeadbeef, 0, 0, 0, 0, kSfci, 0, 0, 0, 0, 0, 0};
constexpr std::array<std::uint32_t, 12> kGetSet{4, 10, 0, 0, kSfci, 0, 1, 0, 0x00746573, 0, 0, 0};
constexpr std::array<std::uint32_t, 10> kQueryBuffer{5, 8, 0, 0, kSfci, 0, 3, 0, 0, 0};
constexpr std::array<std::uint32_t, 10> kGetLanguage{4, 8, 0, 0, kSfci, 0, 0, 0, 0, 0};
constexpr std::array<std::uint32_t, 10> kGetLanguageCount{4, 8, 0, 0, kSfci, 0, 6, 0, 0, 0};
constexpr std::array<std::uint32_t, 11> kMakeLanguage{4, 9, 0, 0, kSfci, 0, 2, 0, 17, 0, 0};
constexpr std::array<std::uint32_t, 13> kGetLanguages{0x01000004, 8, 0, 0, 0, 0, 0, 0, kSfci, 0, 5, 0, 0};
constexpr std::array<std::uint32_t, 2> kCmifClose{2, 0};
constexpr std::array<std::uint32_t, 5> kTipcRegister{0x10, 0x80000000, 1, 0xfeedface, 0};
constexpr std::array<std::uint32_t, 4> kTipcGetSet{0x11, 2, 0x00746573, 0};
constexpr std::array<std::uint32_t, 5> kTipcDetach{0x14, 0x80000000, 1, 0, 0};
constexpr std::array<std::uint32_t, 2> kTipcClose{0xf, 0};
constexpr std::array<std::uint32_t, 10> kConvertToDomain{5, 8, 0, 0, kSfci, 0, 0, 0, 0, 0};
constexpr std::array<std::uint32_t, 11> kCopyFromDomain{5, 9, 0, 0, kSfci, 0, 1, 0, 1, 0, 0};
constexpr std::array<std::uint32_t, 10> kCloneCurrentObject{7, 8, 0, 0, kSfci, 1, 2, 0, 0, 0};
constexpr std::array<std::uint32_t, 14> kDomainGetLanguage{4, 12, 0, 0, 0x00100001, 0, 0, 0, kSfci, 0, 0, 0, 0, 0};
constexpr std::array<std::uint32_t, 17> kDomainGetLanguages{
    0x01000004, 12, 0, 0, 0, 0, 0, 0, 0x00100001, 0, 0, 0, kSfci, 0, 5, 0, 0,
};
constexpr std::array<std::uint32_t, 10> kDomainCloseObject{4, 8, 0, 0, 2, 0, 0, 0, 0, 0};

template <std::size_t N>
auto BindReceive(std::array<std::uint32_t, N> packet, std::uint64_t address, std::uint64_t size,
                 std::uint32_t mode = 0) {
    packet[2] = static_cast<std::uint32_t>(size);
    packet[3] = static_cast<std::uint32_t>(address);
    packet[4] = static_cast<std::uint32_t>(((address >> 36) & 0x3fffff) << 2 |
                                           ((size >> 32) & 0xf) << 24 | ((address >> 32) & 0xf) << 28) | mode;
    return packet;
}

BiwaNsoResult Failure(std::string_view message) {
    std::cerr << message << '\n';
    return BIWA_NSO_HOST_CALLBACK_FAILED;
}

bool CheckFontOverrides(const std::filesystem::path& directory) {
    using namespace biwa::runtime;
    const auto& defaults = DefaultSharedFonts();
    const auto& symbol = defaults.entries.back();
    const auto ttf = std::span(defaults.image).subspan(symbol.offset, symbol.size);
    if (ttf.size() % 4 != 0) {
        return false;
    }
    const auto raw_path = directory / "standard.ttf";
    const auto wrapped_path = directory / "korean.bfttf";
    const auto absent = ReadSharedFontOverrides(directory);
    if (!absent || *absent || !biwa::WriteFileAtomic(raw_path, ttf)) {
        return false;
    }
    std::vector<std::uint32_t> wrapped(2 + ttf.size() / 4);
    constexpr std::uint32_t key = 0x06186249;
    wrapped[0] = 0x18029a7f;
    wrapped[1] = std::byteswap(symbol.size) ^ key;
    std::memcpy(wrapped.data() + 2, ttf.data(), ttf.size());
    for (auto& word : wrapped) {
        word ^= key;
    }
    if (!biwa::WriteFileAtomic(wrapped_path, std::as_bytes(std::span(wrapped)))) {
        return false;
    }
    const auto fonts = ReadSharedFontOverrides(directory);
    if (!fonts || !*fonts) {
        return false;
    }
    for (const auto type : {0, 4}) {
        const auto& entry = (*fonts)->entries[type];
        if (!std::ranges::equal(std::span((*fonts)->image).subspan(entry.offset, entry.size), ttf)) {
            return false;
        }
    }
    const auto& original = defaults.entries[3];
    const auto& retained = (*fonts)->entries[3];
    if (!std::ranges::equal(std::span((*fonts)->image).subspan(retained.offset, retained.size),
                            std::span(defaults.image).subspan(original.offset, original.size))) {
        return false;
    }
    if (!biwa::WriteFileAtomic(wrapped_path, std::as_bytes(std::span(wrapped).first(3)))) {
        return false;
    }
    const auto invalid = ReadSharedFontOverrides(directory);
    return !invalid && invalid.error().code() == biwa::Errc::kCorrupt;
}

struct StyleWait {
    std::binary_semaphore started{0};
    std::binary_semaphore notified{0};
};

BiwaNsoResult WaitForStyle(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto& wait = *static_cast<StyleWait*>(context->port_data);
    cpu->x[1] = cpu->x[0];
    cpu->x[2] = 1;
    cpu->x[3] = UINT64_MAX;
    wait.started.release();
    if (biwa_nso_svc(cpu, context, 0x18) != BIWA_NSO_OK || cpu->x[0] || cpu->x[1]) {
        return Failure("HID style event wait failed");
    }
    wait.notified.release();
    return biwa_nso_svc(cpu, context, 0x0a);
}

BiwaNsoResult ExerciseIpc(BiwaCpu* cpu, BiwaNsoContext* context) {
    const auto bootstrap_handle = static_cast<std::uint32_t>(cpu->x[1]);
    const auto buffer = cpu->tpidrro_el0;
    constexpr std::array name{'s', 'm', ':', '\0'};
    constexpr std::array unknown{'n', 'o', 'p', '\0'};
    constexpr std::array too_long{'s', 'm', ':', 'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x'};
    const auto name_address = cpu->sp - name.size();
    std::array<std::uint32_t, 64> reply{};

    const auto invoke = [&](std::uint16_t number, std::uint32_t result) {
        return biwa_nso_svc(cpu, context, number) == BIWA_NSO_OK && context->svc == 0 && cpu->x[0] == result;
    };
    const auto connect = [&](std::uint64_t address, std::uint32_t result) {
        cpu->x[1] = address;
        return invoke(kConnectToNamedPort, result) && (result == 0 ? cpu->x[1] != 0 : cpu->x[1] == 0);
    };
    const auto with_handle = [&](std::uint16_t number, std::uint64_t handle, std::uint32_t result) {
        cpu->x[0] = handle;
        return invoke(number, result);
    };
    constexpr std::uint64_t mapped_address = 0x120000;
    const auto map_shared = [&](std::uint16_t svc, std::uint32_t handle, std::uint64_t size,
                                std::uint32_t permission, std::uint32_t expected) {
        cpu->x[1] = mapped_address;
        cpu->x[2] = size;
        cpu->x[3] = permission;
        return with_handle(svc, handle, expected);
    };
    const auto send = [&](std::uint64_t handle, std::span<const std::uint32_t> words, std::uint32_t transport = 0) {
        return context->write(context->state, buffer, words.data(), words.size_bytes()) &&
               with_handle(kSendSyncRequest, handle, transport) &&
               context->read(context->state, buffer, reply.data(), sizeof(reply));
    };
    const auto response = [&](std::uint32_t result, std::uint32_t flags = 6) {
        return reply[0] == 0 && reply[1] == flags && reply[4] == kSfco && reply[5] == 0 && reply[6] == result && reply[7] == 0;
    };
    const auto tipc_response = [&](std::uint32_t tag, std::uint32_t result, bool moved = false) {
        if (moved) {
            return reply[0] == tag && reply[1] == 0x80000001 && reply[2] == 0x20 && reply[3] != 0 && reply[4] == result;
        }
        return reply[0] == tag && reply[1] == 1 && reply[2] == result;
    };
    const auto domain_response = [&](std::uint32_t result, std::uint32_t raw_words = 10) {
        return reply[0] == 0 && reply[1] == raw_words && reply[4] == 0 && reply[5] == 0 && reply[6] == 0 &&
               reply[7] == 0 && reply[8] == kSfco && reply[9] == 0 && reply[10] == result && reply[11] == 0;
    };
    const auto rejected = [&](std::uint32_t handle, std::span<const std::uint32_t> words, std::uint32_t status) {
        return send(handle, words, status) && std::equal(words.begin(), words.end(), reply.begin());
    };

    constexpr std::uint32_t marker = 0xfedcba98;
    if (!context->write(context->state, buffer + sizeof(reply), &marker, sizeof(marker)) ||
        !rejected(0x10001, kGetLanguage, 0xe401) || !connect(UINT64_MAX, 0xe601) ||
        !context->write(context->state, cpu->sp - too_long.size(), too_long.data(), too_long.size()) ||
        !connect(cpu->sp - too_long.size(), 0xee01) ||
        !context->write(context->state, name_address, unknown.data(), unknown.size()) || !connect(name_address, 0xf201) ||
        !context->write(context->state, name_address, name.data(), name.size()) || !connect(name_address, 0)) {
        return Failure("ConnectToNamedPort must check guest strings and start with an empty session table");
    }
    const auto manager = static_cast<std::uint32_t>(cpu->x[1]);
    if (manager == bootstrap_handle || !send(manager, kQueryBuffer) || !response(0, 7) || reply[8] != 0 ||
        !send(manager, kGetSet) || !response(0x415) ||
        !send(manager, kTipcGetSet) || !tipc_response(0x11, 0x415)) {
        return Failure("The SM session needs registration and advertises a zero-length pointer buffer");
    }

    auto invalid = kGetSet;
    invalid[1] = 0x3ff;
    if (!rejected(manager, invalid, 0x1c01)) {
        return Failure("A raw-data count beyond the 0x100-byte command buffer must be rejected intact");
    }
    invalid[1] = 8;  // The physically present service name is outside the declared payload.
    if (!rejected(manager, invalid, 0x1c01)) {
        return Failure("Truncated raw arguments must not be read from padding or stale bytes");
    }
    auto incoming_handle = kRegister;
    incoming_handle[2] |= 0x20;
    if (!rejected(manager, incoming_handle, 0xfe01)) {
        return Failure("Unsupported input handle descriptors must be rejected intact");
    }
    auto truncated_tipc = kTipcGetSet;
    truncated_tipc[1] = 1;
    auto oversized_tipc = kTipcRegister;
    oversized_tipc[1] |= 0x3ff;
    auto malformed_close = kTipcClose;
    malformed_close[1] = 1;
    constexpr std::array<std::uint32_t, 2> no_pid{0x10, 0};
    constexpr std::array<std::uint32_t, 2> unknown_tipc{0xffff, 0};
    if (!rejected(manager, truncated_tipc, 0x1c01) || !rejected(manager, oversized_tipc, 0x1c01) ||
        !rejected(manager, malformed_close, 0x1c01) ||
        !send(manager, no_pid) || !tipc_response(0x10, 0x415) ||
        !send(manager, unknown_tipc) || !tipc_response(0xffff, 0x1423)) {
        return Failure("TIPC must bound inline arguments and frame method errors as TIPC replies");
    }
    cpu->tpidrro_el0 = context->base;
    const auto read_only = with_handle(kSendSyncRequest, manager, 0xe601);
    cpu->tpidrro_el0 = buffer + 0xd80;
    const auto crossing = with_handle(kSendSyncRequest, manager, 0xe601);
    cpu->tpidrro_el0 = buffer;
    if (!read_only || !crossing) {
        return Failure("SendSyncRequest requires a fully readable and writable command buffer");
    }

    auto missing_service = kGetSet;
    missing_service[8] = 0x3a7366;  // "fs:"
    if (!send(manager, kRegister) || !response(0) ||
        !send(manager, missing_service) || !response(0xe15) ||
        !send(manager, kGetSet) || !response(0, 0x80000004) || reply[2] != 0x20 || reply[3] == 0) {
        return Failure("SM must return a service result and move the handle only for a registered service");
    }
    const auto settings = reply[3];

    auto get_logger = kGetSet;
    get_logger[8] = 0x6d6c;  // "lm"
    const auto moved = [&] { return response(0, 0x80000004) && reply[2] == 0x20 && reply[3] != 0; };
    if (!send(manager, get_logger) || !moved()) {
        return Failure("SM must open an lm session");
    }
    const auto lm = reply[3];
    auto query_with_context = kQueryBuffer;
    query_with_context[0] = 7;
    query_with_context[5] = 1;
    query_with_context[7] = marker;
    if (!send(lm, query_with_context) || !response(0, 7) || reply[8] != 0 ||
        !send(lm, kConvertToDomain) || !response(0, 7) || reply[8] == 0) {
        return Failure("LM must accept a contextual CMIF control request and convert to a domain");
    }
    const auto logger_root = reply[8];
    constexpr std::array<std::uint32_t, 20> open_logger_template{
        6, 0x8000000e, 1, 0, 0, 0, 0, 0,
        0x00180001, 0, 0, marker, kSfci, 1, 0, 0, 0, 0,
    };
    auto open_logger = open_logger_template;
    open_logger[9] = logger_root;
    if (!send(lm, open_logger) || reply[4] != 1 || reply[8] != kSfco || reply[10] != 0 ||
        reply[12] == 0 || reply[12] == logger_root || !with_handle(kCloseHandle, lm, 0)) {
        return Failure("LM must open a logger from a contextual request with a PID descriptor");
    }

    auto get_time = kGetSet;
    get_time[8] = 0x656d6974;
    get_time[9] = 0x753a;  // "time:u"
    if (!send(manager, get_time) || !moved()) {
        return Failure("SM must return a time:u session");
    }
    const auto time_service = reply[3];
    std::array<std::uint32_t, 5> clocks{};
    for (std::uint32_t id = 0; id < clocks.size(); ++id) {
        auto open = kGetLanguage;
        open[6] = id;
        if (!send(time_service, open) || !moved() || std::ranges::find(clocks, reply[3]) != clocks.end()) {
            return Failure("time:u must return independent sessions for its standard interfaces");
        }
        clocks[id] = reply[3];
    }
    using namespace std::chrono;
    auto calendar = kGetSet;
    calendar[6] = 101;
    calendar[8] = 1709210096;  // 2024-02-29 12:34:56 UTC
    if (!send(clocks[3], calendar) || !response(0, 14) || reply[8] != 0x1d0207e8 ||
        reply[9] != 0x0038220c || reply[10] != 4 || reply[11] != 59 ||
        reply[12] != 0x00435455 || reply[13] || reply[14] || reply[15]) {
        return Failure("The console calendar must return leap day with UTC additional info");
    }
    calendar[8] = calendar[9] = UINT32_MAX;
    if (!send(clocks[3], calendar) || !response(0, 14) || reply[8] != 0x1f0c07b1 ||
        reply[9] != 0x003b3b17 || reply[10] != 3 || reply[11] != 364) {
        return Failure("Negative POSIX time must round down to the preceding calendar date");
    }
    const auto before = floor<seconds>(system_clock::now()).time_since_epoch().count();
    if (!send(clocks[0], kGetLanguage) || !response(0, 8)) {
        return Failure("The user system clock must reply with a POSIX timestamp");
    }
    const auto time = reply[8] | (std::uint64_t{reply[9]} << 32);
    const auto after = floor<seconds>(system_clock::now()).time_since_epoch().count();
    if (time < static_cast<std::uint64_t>(std::min(before, after)) ||
        time > static_cast<std::uint64_t>(std::max(before, after)) ||
        !std::ranges::all_of(clocks, [&](auto handle) { return with_handle(kCloseHandle, handle, 0); })) {
        return Failure("time:u must report the host clock and release its sessions");
    }
    if (!send(time_service, kConvertToDomain) || !response(0, 7) || reply[8] == 0) {
        return Failure("time:u must expose a domain root for SDK clients");
    }
    auto clock_request = kDomainGetLanguage;
    clock_request[5] = reply[8];
    if (!send(time_service, clock_request) || reply[4] != 1 || reply[10] != 0 || reply[12] == 0) {
        return Failure("A time clock service must be returned as a domain child");
    }
    clock_request[10] = 20;  // GetSharedMemoryNativeHandle.
    if (!send(time_service, clock_request) || reply[1] != 0x80000008 || reply[2] != 2 ||
        reply[3] == 0 || reply[4] != 0 || reply[8] != kSfco || reply[10] != 0) {
        return Failure("The time service must return a copied shared-memory handle in a domain reply");
    }
    const auto clock_memory = reply[3];
    std::array<std::uint64_t, 12> clock_page{};
    if (!map_shared(0x13, clock_memory, 0x1000, 1, 0) ||
        !context->read(context->state, mapped_address, clock_page.data(), sizeof(clock_page)) ||
        clock_page[8] == 0 || clock_page[8] > time || time - clock_page[8] > 60 ||
        (clock_page[2] == 0 && clock_page[3] == 0) || clock_page[2] != clock_page[10] || clock_page[3] != clock_page[11] ||
        context->write(context->state, mapped_address, clock_page.data(), sizeof(clock_page)) ||
        !map_shared(0x14, clock_memory, 0x1000, 0, 0) || !with_handle(kCloseHandle, clock_memory, 0) ||
        !with_handle(kCloseHandle, time_service, 0)) {
        return Failure("The shared time page must expose consistent source IDs and a read-only wall clock");
    }

    auto get_fonts = kGetSet;
    get_fonts[8] = 0x753a6c70;  // "pl:u"
    if (!send(manager, get_fonts) || !moved()) {
        return Failure("SM must open the platform font service");
    }
    const auto fonts = reply[3];
    auto font = kMakeLanguage;
    std::array<std::uint32_t, 6> offsets{}, sizes{};
    for (std::uint32_t type = 0; type < sizes.size(); ++type) {
        font[8] = type;
        font[6] = 0;
        if (!send(fonts, font) || !response(0)) {
            return Failure("pl:u must accept RequestLoad for all six types");
        }
        font[6] = 1;
        if (!send(fonts, font) || !response(0, 7) || reply[8] != 1) {
            return Failure("pl:u must report loaded fonts");
        }
        font[6] = 2;
        if (!send(fonts, font) || !response(0, 7) || reply[8] < 12) {
            return Failure("pl:u must report a nonempty TrueType font");
        }
        sizes[type] = reply[8];
        font[6] = 3;
        if (!send(fonts, font) || !response(0, 7) || reply[8] < 8 || reply[8] + sizes[type] > 0x1100000 ||
            (type > 0 && reply[8] - 8 < offsets[type - 1] + sizes[type - 1])) {
            return Failure("pl:u font offsets must follow separate eight-byte headers");
        }
        offsets[type] = reply[8];
    }
    font[8] = 6;
    if (!rejected(fonts, font, 0x1c01)) {
        return Failure("pl:u must reject an out-of-range font type");
    }
    auto get_font_memory = kGetLanguage;
    get_font_memory[6] = 4;
    if (!send(fonts, get_font_memory) || !response(0, 0x80000004) || reply[2] != 2 || reply[3] == 0) {
        return Failure("pl:u must copy a shared-memory handle");
    }
    const auto font_memory = reply[3];
    if (!map_shared(0x13, font_memory, 0x1000, 1, 0xca01) ||
        !map_shared(0x13, font_memory, 0x1100000, 3, 0xd801) ||
        !map_shared(0x13, font_memory, 0x1100000, 1, 0)) {
        return Failure("The font mapping must be 17 MiB and read-only");
    }
    for (std::size_t type = 0; type < sizes.size(); ++type) {
        std::array<std::uint32_t, 3> header{};
        const auto address = mapped_address + offsets[type] - 8;
        if (!context->read(context->state, address, header.data(), sizeof(header)) ||
            header != std::array{0x18029a7fu, std::byteswap(sizes[type] ^ 0x49621806u), 0x100u} ||
            context->write(context->state, address, header.data(), sizeof(header))) {
            return Failure("Shared font offsets must point at raw TrueType bytes in read-only memory");
        }
    }
    std::array<std::uint32_t, 21> list{0x03000004, 10};
    constexpr auto output_bytes = sizeof(sizes);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto address = cpu->sp - 0x100 + i * output_bytes;
        const auto descriptor = BindReceive(std::array<std::uint32_t, 5>{}, address, output_bytes);
        std::ranges::copy(std::span(descriptor).subspan(2), list.begin() + 2 + i * 3);
    }
    list[12] = kSfci;
    list[14] = 5;
    list[16] = 0x482d687a;  // "zh-Hans"
    list[17] = 0x00736e61;
    constexpr std::array<std::uint32_t, 6> priority{1, 2, 0, 3, 4, 5};
    std::array<std::array<std::uint32_t, 6>, 3> metadata{};
    if (!send(fonts, list) || !response(0, 8) || reply[8] != 1 || reply[9] != priority.size() ||
        !context->read(context->state, cpu->sp - 0x100, metadata.data(), sizeof(metadata)) ||
        metadata[0] != priority) {
        return Failure("pl:u must write all three receive arrays and prioritize Simplified Chinese");
    }
    for (std::size_t i = 0; i < priority.size(); ++i) {
        if (metadata[1][i] != offsets[priority[i]] || metadata[2][i] != sizes[priority[i]]) {
            return Failure("pl:u priority offsets and sizes must agree with the per-font queries");
        }
    }
    const auto bad_output = BindReceive(std::array<std::uint32_t, 5>{}, buffer, output_bytes);
    std::ranges::copy(std::span(bad_output).subspan(2), list.begin() + 8);
    if (!rejected(fonts, list, 0xd401) || !map_shared(0x14, font_memory, 0x1100000, 0, 0) ||
        context->read(context->state, mapped_address, metadata.data(), sizeof(metadata)) ||
        !with_handle(kCloseHandle, font_memory, 0) || !with_handle(kCloseHandle, fonts, 0)) {
        return Failure("pl:u must reject an overlapping IPC output and remove the mapping on unmap");
    }

    auto get_audren = kGetSet;
    get_audren[8] = 0x72647561;
    get_audren[9] = 0x753a6e65;  // "audren:u"
    if (!send(manager, get_audren) || !moved()) {
        return Failure("SM must open the audio renderer manager");
    }
    const auto audren = reply[3];
    constexpr std::array<std::uint32_t, 14> get_audio_device{
        6, 12, 0, 0, kSfci, 1, 4, 0, 0x3f564552, 0, 0, 0, 0, 0,
    };
    if (!send(audren, get_audio_device) || !moved()) {
        return Failure("audren:u must open the headless audio device");
    }
    const auto audio_device = reply[3];
    const auto audio_names_address = cpu->sp - 0x300;
    constexpr std::array<std::uint32_t, 16> list_audio_devices{
        0x01000006, 0xc09, 0, 0, 0, 0, 0, 0, kSfci, 1, 6, 0, 0, 1, 0, 0,
    };
    constexpr char expected_audio_name[0x100] = "AudioTvOutput";
    std::array<char, sizeof(expected_audio_name)> audio_name{};
    if (!send(audio_device, BindReceive(list_audio_devices, audio_names_address, sizeof(audio_name))) ||
        !response(0, 7) || reply[8] != 1 ||
        !context->read(context->state, audio_names_address, audio_name.data(), sizeof(audio_name)) ||
        !std::ranges::equal(audio_name, expected_audio_name) ||
        !send(audio_device, BindReceive(list_audio_devices, audio_names_address, sizeof(audio_name) - 1)) ||
        !response(0, 7) || reply[8] != 0) {
        return Failure("IAudioDevice must enumerate a complete, bounded auto-select device name");
    }
    std::array<std::uint32_t, 16> device_volume{
        0x00110006, 9, 0, 0, 0, 0, 0, 0, kSfci, 1, 7, 0, 0x40000000, 0, 0, 0,
    };
    const auto audio_name_alias = BindReceive(std::array<std::uint32_t, 5>{}, audio_names_address, sizeof(audio_name));
    std::ranges::copy(std::span(audio_name_alias).subspan(2), device_volume.begin() + 4);
    if (!send(audio_device, device_volume) || !response(0)) {
        return Failure("IAudioDevice must accept the virtual device volume");
    }
    device_volume[1] = 8;
    device_volume[10] = 8;
    if (!send(audio_device, device_volume) || !response(0, 7) || reply[8] != 0x40000000 ||
        !with_handle(kCloseHandle, audio_device, 0)) {
        return Failure("IAudioDevice must return the configured virtual volume");
    }
    constexpr std::array<std::uint32_t, 13> audio_config{
        48000, 240, 30, 1, 96, 1, 14, 0, 1, 0, 0, 0, 0x3f564552,
    };
    std::array<std::uint32_t, 23> size_query{4, 21, 0, 0, kSfci, 0, 1, 0};
    std::ranges::copy(audio_config, size_query.begin() + 8);
    if (!send(audren, size_query) || !response(0, 8) || reply[8] != 0x67000 || reply[9] != 0) {
        return Failure("audren:u must return the REV15 work-buffer size");
    }
    const auto work = reply[8];
    cpu->x[1] = cpu->sp - 0x80000;
    cpu->x[2] = work;
    cpu->x[3] = 0;
    if (!invoke(0x15, 0) || cpu->x[1] == 0) {
        return Failure("The kernel must create a typed transfer-memory handle for the audio buffer");
    }
    const auto transfer = static_cast<std::uint32_t>(cpu->x[1]);
    std::array<std::uint32_t, 33> open_audio{
        4, 0x8000001a, 5, 0, 0, transfer, biwa::runtime::kCurrentProcessHandle, 0, kSfci,
    };
    std::ranges::copy(audio_config, open_audio.begin() + 12);
    open_audio[26] = work;
    if (!send(audren, open_audio) || !moved() || !with_handle(kCloseHandle, transfer, 0)) {
        return Failure("OpenAudioRenderer must accept a work-buffer handle and return a renderer");
    }
    const auto renderer = reply[3];
    auto audio_call = kGetLanguage;
    audio_call[6] = 7;
    if (!send(renderer, audio_call) || !response(0, 0x80000004) || reply[2] != 2 || reply[3] == 0) {
        return Failure("The renderer must copy a system event handle");
    }
    const auto frame_event = reply[3];
    const auto handles_address = cpu->sp - 0x180;
    const auto wait_frame = [&](std::uint32_t delay, std::uint32_t result) {
        cpu->x[1] = handles_address;
        cpu->x[2] = 1;
        cpu->x[3] = delay;
        return invoke(0x18, result);
    };
    audio_call[6] = 5;
    if (!context->write(context->state, handles_address, &frame_event, sizeof(frame_event)) ||
        !wait_frame(0, 0xea01) || !send(renderer, audio_call) || !response(0) ||
        !wait_frame(1000000000, 0) || cpu->x[1] != 0 || !with_handle(0x17, frame_event, 0) ||
        !wait_frame(1000000000, 0)) {
        return Failure("The audio event must wake Horizon waiters on consecutive frames");
    }
    audio_call[6] = 6;
    if (!send(renderer, audio_call) || !response(0) || !wait_frame(0, 0xea01) ||
        !with_handle(kCloseHandle, frame_event, 0) || !with_handle(kCloseHandle, renderer, 0) ||
        !with_handle(kCloseHandle, audren, 0)) {
        return Failure("Stopping the renderer must stop its frame event");
    }

    auto get_audout = kGetSet;
    get_audout[8] = 0x6f647561;
    get_audout[9] = 0x753a7475;
    if (!send(manager, get_audout) || !moved()) return Failure("SM must open audout:u");
    const auto outputs = reply[3];
    std::array<std::uint32_t, 24> open_out{
        0x01100004, 0x8000000c, 3, 0, 0, biwa::runtime::kCurrentProcessHandle, 0, 0, 0, 0, 0, 0, kSfci, 0, 1, 0, 48000, 2};
    std::ranges::copy(std::span(audio_name_alias).subspan(2), open_out.begin() + 9);
    if (!send(outputs, open_out) || !response(0, 0x80000008) || reply[8] != 48000 || reply[9] != 2 || reply[10] != 2)
        return Failure("OpenAudioOut must negotiate PCM16 stereo");
    const auto out_handle = reply[3];
    audio_call[6] = 4;
    if (!send(out_handle, audio_call) || !response(0, 0x80000004) || reply[2] != 2)
        return Failure("AudioOut must return a buffer event");
    const auto released_event = reply[3];
    const std::array<std::uint64_t, 5> descriptor{0, audio_names_address + 64, 8, 4, 4};
    const auto append =
        BindReceive(std::array<std::uint32_t, 15>{0x00100004, 10, 0, 0, 0, 0, 0, 0, kSfci, 0, 3, 0, 37, 0, 0},
                    audio_names_address, sizeof(descriptor));
    audio_call[6] = 1;
    if (!context->write(context->state, audio_names_address, descriptor.data(), sizeof(descriptor)) ||
        !context->write(context->state, handles_address, &released_event, sizeof(released_event)) ||
        !send(out_handle, append) || !response(0) || !wait_frame(0, 0xea01) || !send(out_handle, audio_call) ||
        !response(0) || !wait_frame(1000000000, 0) || !with_handle(0x17, released_event, 0))
        return Failure("AudioOut must signal only after playback consumes the submitted tag");
    std::uint64_t tag = 0;
    if (!send(out_handle, BindReceive(kGetLanguages, audio_names_address, 8)) || !response(0, 7) || reply[8] != 1 ||
        !context->read(context->state, audio_names_address, &tag, sizeof(tag)) || tag != 37 ||
        !with_handle(kCloseHandle, released_event, 0) || !with_handle(kCloseHandle, out_handle, 0) ||
        !with_handle(kCloseHandle, outputs, 0))
        return Failure("AudioOut buffer release mismatch");

    auto get_account = kGetSet;
    get_account[8] = 0x3a636361;
    get_account[9] = 0x3075;  // "acc:u0"
    if (!send(manager, get_account) || !moved()) {
        return Failure("SM must open the application account service");
    }
    const auto account = reply[3];
    if (!send(account, kConvertToDomain) || !response(0, 7) || reply[8] == 0) {
        return Failure("The account service must return a root domain object");
    }
    const auto account_root = reply[8];
    const std::array<std::uint32_t, 20> initialize_account{
        6, 0x8000000e, 1, 0, 0, 0, 0, 0, 0x00180001, account_root, 0, 0, kSfci, 1, 160, 0, 0, 0, 0, 0,
    };
    auto switch_locked = kDomainGetLanguage;
    switch_locked[5] = account_root;
    switch_locked[10] = 150;
    const std::array<std::uint32_t, 18> open_account_manager{
        6, 16, 0, 0, 0x00200001, account_root, 0, 0, kSfci, 1, 101, 0, 1, 0, 0, 0, 0, 0,
    };
    if (!send(account, initialize_account) || !domain_response(0) ||
        !send(account, switch_locked) || !domain_response(0, 11) || reply[12] != 0 ||
        !send(account, open_account_manager) || reply[4] != 1 || reply[10] != 0 || reply[12] == 0 ||
        !with_handle(kCloseHandle, account, 0)) {
        return Failure("The account service must initialize, report unlocked user switching, and open the local user");
    }

    auto get_applet = kGetSet;
    get_applet[8] = 0x6c707061;
    get_applet[9] = 0x454f7465;  // "appletOE"
    if (!send(manager, get_applet) || !moved()) {
        return Failure("SM must open the application applet service");
    }
    const auto applet = reply[3];
    if (!send(applet, kConvertToDomain) || !response(0, 7) || reply[8] == 0) {
        return Failure("The applet service must return a root domain object");
    }
    const auto applet_root = reply[8];
    const std::array<std::uint32_t, 20> open_proxy{
        6, 0x8000000e, 3, 0, 0, biwa::runtime::kCurrentProcessHandle, 0, 0,
        0x00180001, applet_root, 0, marker, kSfci, 1, 0, 0, 0, 0,
    };
    auto wrong_process = open_proxy;
    wrong_process[5] = biwa::runtime::kCurrentThreadHandle;
    if (!rejected(applet, wrong_process, 0xe401) || !send(applet, open_proxy) ||
        reply[4] != 1 || reply[10] != 0 || reply[12] == 0) {
        return Failure("The application proxy must validate its copied process handle");
    }
    auto open_controller = kDomainGetLanguage;
    open_controller[5] = reply[12];
    open_controller[10] = 1;  // GetSelfController.
    if (!send(applet, open_controller) || reply[4] != 1 || reply[10] != 0 || reply[12] == 0) {
        return Failure("The application proxy must open its self controller");
    }
    const auto applet_self = reply[12];
    const std::array<std::uint32_t, 15> notify{
        4, 13, 0, 0, 0x00110001, applet_self, 0, 0, kSfci, 0, 11, 0, 1, 0, 0,
    };
    if (!send(applet, notify) || !domain_response(0)) {
        return Failure("Domain input can carry one byte of Boolean data and word alignment padding");
    }
    auto get_idle = kDomainGetLanguage;
    get_idle[5] = applet_self;
    get_idle[10] = 63;
    auto set_idle = notify;
    set_idle[4] = 0x00140001;
    set_idle[10] = 62;
    const auto idle_is = [&](std::uint32_t mode) {
        return send(applet, get_idle) && domain_response(0, 11) && reply[12] == mode;
    };
    if (!idle_is(0)) return Failure("Idle time extension must default to disabled");
    for (const auto mode : {1u, 2u, 0u}) {
        set_idle[12] = mode;
        if (!send(applet, set_idle) || !domain_response(0) || !idle_is(mode)) {
            return Failure("Idle time extension must round-trip through the self controller");
        }
    }
    set_idle[12] = 3;
    auto short_idle = notify;
    short_idle[10] = 62;
    if (!rejected(applet, set_idle, 0x1c01) || !rejected(applet, short_idle, 0x1c01) || !idle_is(0)) {
        return Failure("Invalid idle time extension requests must leave the setting unchanged");
    }
    auto applet_event = kDomainGetLanguage;
    const auto read_event = [&](std::uint32_t object, std::uint32_t command) {
        applet_event[5] = object;
        applet_event[10] = command;
        return send(applet, applet_event) && reply[1] == 0x80000008 && reply[2] == 2 &&
               reply[3] != 0 && reply[4] == 0 && reply[8] == kSfco && reply[10] == 0;
    };
    if (!read_event(applet_self, 91) || !with_handle(kCloseHandle, reply[3], 0)) {
        return Failure("GetAccumulatedSuspendedTickChangedEvent must return a copied handle");
    }
    if (!read_event(applet_self, 9)) {
        return Failure("GetLibraryAppletLaunchableEvent must return a copied handle");
    }
    const auto launchable = reply[3];
    cpu->x[1] = cpu->sp - 16;
    cpu->x[2] = 1;
    cpu->x[3] = 0;
    if (!context->write(context->state, cpu->x[1], &launchable, sizeof(launchable)) ||
        !invoke(0x18, 0) || cpu->x[1] != 0 || !with_handle(kCloseHandle, launchable, 0)) {
        return Failure("The foreground process must be allowed to launch a library applet");
    }
    open_controller[10] = 20;  // GetApplicationFunctions.
    if (!send(applet, open_controller) || reply[4] != 1 || reply[10] != 0 || reply[12] == 0) {
        return Failure("The application proxy must open its application functions");
    }
    const auto applet_functions = reply[12];
    if (!read_event(applet_functions, 130) || !with_handle(kCloseHandle, reply[3], 0)) {
        return Failure("GetGpuErrorDetectedSystemEvent must return a copied handle");
    }
    if (!read_event(applet_functions, 210)) {
        return Failure("Operation mode changes must use a copied readable event");
    }
    const auto operation_event = reply[3];
    cpu->x[1] = cpu->sp - 16;
    cpu->x[2] = 1;
    cpu->x[3] = 0;
    if (!context->write(context->state, cpu->x[1], &operation_event, sizeof(operation_event)) ||
        !invoke(0x18, 0xea01) || !with_handle(kCloseHandle, operation_event, 0)) {
        return Failure("The handheld operation mode event must remain idle");
    }
    const std::array<std::uint32_t, 15> pop_launch_parameter{
        6, 13, 0, 0, 0x00140001, applet_event[5], 0, 0, kSfci, 1, 1, 0, 2, 0, 0,
    };
    if (!send(applet, pop_launch_parameter) || reply[4] != 1 || reply[10] != 0 || reply[12] == 0) {
        return Failure("The launch parameter channel must supply the local user storage once");
    }
    auto open_user_storage = kDomainGetLanguage;
    open_user_storage[5] = reply[12];
    if (!send(applet, open_user_storage) || reply[4] != 1 || reply[10] != 0 || reply[12] == 0) {
        return Failure("The launch parameter storage must open an accessor");
    }
    auto user_size = kDomainGetLanguage;
    user_size[5] = reply[12];
    const std::array<std::uint32_t, 22> read_user{
        0x01000006, 0xc0f, 0, 0, 0, 0, 0, 0, 0x00180001, user_size[5], 0, 0, kSfci, 1, 11, 0, 0, 0, 0, 0, 0, 0,
    };
    std::array<std::uint32_t, 0x88 / sizeof(std::uint32_t)> user{};
    const auto user_output = cpu->sp - 0x200;
    auto unsupported_pointer = BindReceive(read_user, user_output, sizeof(user));
    unsupported_pointer[21] = 1 << 16;
    if (!send(applet, user_size) || !domain_response(0, 12) || reply[12] != sizeof(user) ||
        !rejected(applet, unsupported_pointer, 0xfe01) ||
        !send(applet, BindReceive(read_user, user_output, sizeof(user))) || !domain_response(0) ||
        !context->read(context->state, user_output, user.data(), sizeof(user)) ||
        user != decltype(user){0xc79497ca, 1, 1} || !send(applet, pop_launch_parameter) || !domain_response(0x480)) {
        return Failure("The applet storage must expose the stable local user record and consume its launch parameter");
    }
    auto get_desired_language = kDomainGetLanguage;
    get_desired_language[5] = applet_event[5];
    get_desired_language[10] = 21;
    if (!send(applet, get_desired_language) || !domain_response(0, 12) || reply[12] != 0x442d6564 || reply[13] != 0x45) {
        return Failure("The applet must return the configured language");
    }
    open_controller[10] = 0;  // GetCommonStateGetter.
    if (!send(applet, open_controller) || reply[4] != 1 || reply[10] != 0 || reply[12] == 0) {
        return Failure("The application proxy must open its common state getter");
    }
    if (!read_event(reply[12], 0)) {
        return Failure("GetEventHandle must return a copied handle");
    }
    const auto event = reply[3];
    std::array<std::uint32_t, 15> boost_mode{
        6, 13, 0, 0, 0x00140001, applet_event[5], 0, 0, kSfci, 1, 66, 0, 1, 0, 0,
    };
    if (!send(applet, boost_mode) || !domain_response(0)) {
        return Failure("The common state getter must accept the fast-load CPU boost mode");
    }
    boost_mode[12] = 0;
    if (!send(applet, boost_mode) || !domain_response(0)) {
        return Failure("The common state getter must restore the normal CPU boost mode");
    }
    boost_mode[12] = 2;
    if (!rejected(applet, boost_mode, 0x1c01)) {
        return Failure("The applet CPU boost request accepts only normal and fast-load modes");
    }
    applet_event[10] = 900;
    if (!send(applet, applet_event) || !domain_response(0)) {
        return Failure("The common state getter must accept the next-program notification setting");
    }
    applet_event[10] = 0x123;
    if (!send(applet, applet_event) || !domain_response(0x1ba0a)) {
        return Failure("An unknown controller command must return a CMIF domain error");
    }
    auto create_layers = kDomainGetLanguage;
    create_layers[5] = applet_self;
    create_layers[10] = 44;
    if (!send(applet, create_layers) || !domain_response(0, 14) || reply[12] == 0 ||
        reply[14] == 0 || reply[12] == reply[14] || reply[13] != 0 || reply[15] != 0) {
        return Failure("The applet must return distinct display and recording layer IDs");
    }
    auto manager_display = kGetLanguage;
    manager_display[6] = 102;
    for (std::uint32_t root_command = 0; root_command < 3; ++root_command) {
        constexpr std::array root_names{0x753a6976u, 0x733a6976u, 0x6d3a6976u};
        auto get_vi = kGetSet;
        get_vi[8] = root_names[root_command];
        if (!send(manager, get_vi) || !moved()) {
            return Failure("SM must open the user, system, and manager VI roots");
        }
        const auto root = reply[3];
        auto get_application_display = kMakeLanguage;
        get_application_display[6] = root_command;
        get_application_display[8] = root_command != 0;
        if (!send(root, get_application_display) || !moved()) {
            return Failure("Each VI root must accept its own GetDisplayService request");
        }
        const auto display = reply[3];
        if (!send(display, manager_display) ||
            (root_command == 2 ? (!moved() || !with_handle(kCloseHandle, reply[3], 0)) : !response(0x1ba0a))) {
            return Failure("Only the manager root may open IManagerDisplayService");
        }
        if (root_command == 2) {
            constexpr std::array<std::uint32_t, 26> open_display{
                4, 24, 0, 0, kSfci, 0, 1010, 0, 0x61666544, 0x00746c75,
            };
            constexpr std::array<std::uint32_t, 12> get_vsync{4, 10, 0, 0, kSfci, 0, 5202, 0, 1, 0, 0, 0};
            if (!send(display, open_display) || !response(0, 8) || reply[8] != 1 ||
                !send(display, get_vsync) || !response(0, 0x80000004) || reply[2] != 2 || reply[3] == 0) {
                return Failure("The default display must return a copied Vsync event handle");
            }
            const auto vsync = reply[3];
            if (!context->write(context->state, cpu->sp - 16, &vsync, sizeof(vsync))) {
                return Failure("Cannot store the Vsync wait handle");
            }
            for (int refresh = 0; refresh < 2; ++refresh) {
                cpu->x[1] = cpu->sp - 16;
                cpu->x[2] = 1;
                cpu->x[3] = 1'000'000'000;
                if (!invoke(0x18, 0) || cpu->x[1] != 0 || !with_handle(0x17, vsync, 0)) {
                    return Failure("Waiting on Vsync must wake at successive refreshes and permit ResetSignal");
                }
            }
            if (!with_handle(kCloseHandle, vsync, 0)) {
                return Failure("The copied Vsync handle must close");
            }
        }
        if (!with_handle(kCloseHandle, display, 0) || !with_handle(kCloseHandle, root, 0)) {
            return Failure("VI root and application sessions must close");
        }
    }
    const auto poll_event = [&](std::uint32_t result) {
        cpu->x[1] = cpu->sp - 16;
        cpu->x[2] = 1;
        cpu->x[3] = 0;
        return invoke(0x18, result) && cpu->x[1] == 0;
    };
    applet_event[10] = 1;  // ReceiveMessage.
    if (!context->write(context->state, cpu->sp - 16, &event, sizeof(event)) || !poll_event(0) ||
        !send(applet, applet_event) || !domain_response(0, 11) || reply[12] != 15 || !poll_event(0xea01) ||
        !send(applet, applet_event) || !domain_response(0x680) ||
        !with_handle(kCloseHandle, event, 0)) {
        return Failure("The applet message event must start signaled and clear after the launch focus message");
    }

    auto get_reports = kGetSet;
    get_reports[8] = 0x70657270;
    get_reports[9] = 0x753a6f;
    if (!send(manager, get_reports) || !moved()) return Failure("SM must open prepo:u");
    const auto reports = reply[3];
    if (!send(reports, kConvertToDomain) || !response(0, 7)) return Failure("Play reports need a domain");
    const auto room = cpu->sp - 0x100;
    const auto data = room + 16;
    std::array<std::uint32_t, 28> report{
        0x110006, 0x80000012, 1, 0, 0,
        static_cast<std::uint32_t>((4u << 16) | ((room >> 32) & 15) << 12 | (room >> 36) << 6),
        static_cast<std::uint32_t>(room), 8, static_cast<std::uint32_t>(data),
        static_cast<std::uint32_t>(((data >> 32) & 15) << 28 | (data >> 36) << 2), 0, 0,
        0x280001, reply[8], 0, 0, kSfci, 1, 10105, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    if (!send(reports, report) || !domain_response(0)) return Failure("Play reports must complete locally");
    report[7] = 0;
    if (!rejected(reports, report, 0x1c01)) return Failure("An empty play report must fail");
    report[7] = 8;
    report[8] = report[9] = 0;
    if (!rejected(reports, report, 0xd401) || !with_handle(kCloseHandle, reports, 0)) {
        return Failure("An unreadable play report must fail even when discarded");
    }

    auto get_media = kGetSet;
    get_media[8] = 0x753a6d6d;
    if (!send(manager, get_media) || !moved()) return Failure("SM must open mm:u");
    const auto media = reply[3];
    std::array<std::uint32_t, 13> initialize{6, 11, 0, 0, kSfci, 1, 4, 0, 5, 8, 0, 0, 0};
    if (!send(media, initialize) || !response(0, 7) || !reply[8]) return Failure("NVDEC needs a clock request ID");
    const auto clock_id = reply[8];
    auto get_rate = kMakeLanguage;
    get_rate[6] = 7;
    get_rate[8] = clock_id;
    auto set_rate = initialize;
    set_rate[6] = 6;
    set_rate[8] = clock_id;
    set_rate[9] = 307200000;
    set_rate[10] = 0;
    auto finalize = get_rate;
    finalize[6] = 5;
    auto short_set = get_rate;
    short_set[6] = 6;
    if (!send(media, get_rate) || !response(0, 7) || reply[8] ||
        !send(media, set_rate) || !response(0) || !rejected(media, short_set, 0x1c01) ||
        !send(media, get_rate) || !response(0, 7) || reply[8] != set_rate[9] ||
        !send(manager, get_media) || !moved()) return Failure("mm:u must retain each validated clock rate");
    const auto other_media = reply[3];
    if (!rejected(other_media, get_rate, 0x1c01) || !with_handle(kCloseHandle, other_media, 0) ||
        !send(media, finalize) || !response(0) || !rejected(media, get_rate, 0x1c01) ||
        !rejected(media, finalize, 0x1c01) || !with_handle(kCloseHandle, media, 0)) {
        return Failure("NVDEC clock request IDs must be live and owned by the calling session");
    }

    auto get_hid = kGetSet;
    get_hid[8] = 0x00646968;
    if (!send(manager, get_hid) || !moved()) {
        return Failure("SM must open the HID service");
    }
    const auto hid = reply[3];
    auto open_vibration_list = kGetLanguage;
    open_vibration_list[6] = 203;
    if (!send(hid, open_vibration_list) || !moved()) {
        return Failure("HID must return an active vibration device list");
    }
    const auto vibration_list = reply[3];
    auto actuator = kMakeLanguage;
    for (auto handle : {0x2004u, 0x12004u, 3u, 0x10003u}) {
        actuator[6] = 0;
        actuator[8] = handle;
        if (!send(vibration_list, actuator) || !response(0)) {
            return Failure("The headless Npad must accept activation on both sides");
        }
        actuator[6] = 200;
        if (!send(hid, actuator) || !response(0, 8) || reply[8] != 1 || reply[9] != 1 + (handle >> 16)) {
            return Failure("HID must identify each actuator and its side");
        }
    }
    actuator[8] = 0x22004;
    if (!rejected(hid, actuator, 0x1c01)) {
        return Failure("HID must reject an invalid actuator index");
    }
    actuator[6] = 0;
    actuator[8] = 0x2003;
    if (!rejected(vibration_list, actuator, 0x1c01) || !with_handle(kCloseHandle, vibration_list, 0)) {
        return Failure("The handheld slot cannot be a FullKey vibration device");
    }
    const std::array<std::uint32_t, 17> activate_npad{
        6, 0x8000000c, 1, 0, 0, 0, 0, 0, kSfci, 1, 109, 0, 5, 0, 1, 0, 0,
    };
    constexpr std::array<std::uint32_t, 2> npad_ids{0, 0x20};
    const auto npad_ids_address = cpu->sp - 0x100;
    const auto x_descriptor = static_cast<std::uint32_t>(sizeof(npad_ids) << 16 |
        ((npad_ids_address >> 32) & 0xf) << 12 | ((npad_ids_address >> 36) & 0x3f) << 6);
    const std::array<std::uint32_t, 17> set_npad_ids{
        0x00010006, 0x8000000a, 1, 0, 0, x_descriptor, static_cast<std::uint32_t>(npad_ids_address), 0,
        kSfci, 1, 102, 0, 1, 0, 0, 0, 0,
    };
    const std::array<std::uint32_t, 19> get_style_event{
        6, 0x8000000e, 1, 0, 0, 0, 0, 0, kSfci, 1, 106, 0, 0x20, 0, 1, 0, 0, 0, 0,
    };
    auto wrong_applet = activate_npad;
    wrong_applet[14] = 2;
    auto set_npad_styles = activate_npad;
    set_npad_styles[10] = 100;
    set_npad_styles[12] = 0x1f;
    auto get_npad_styles = kRegister;
    get_npad_styles[10] = 101;
    get_npad_styles[12] = 1;
    auto unreadable_ids = set_npad_ids;
    unreadable_ids[5] = sizeof(npad_ids) << 16;
    unreadable_ids[6] = 0;
    if (!send(hid, kQueryBuffer) || !response(0, 7) || reply[8] < sizeof(npad_ids) ||
        !send(hid, wrong_applet) || !response(0x415) || !send(hid, activate_npad) || !response(0) ||
        !context->write(context->state, npad_ids_address, npad_ids.data(), sizeof(npad_ids)) ||
        !rejected(hid, unreadable_ids, 0xd401) || !send(hid, set_npad_ids) || !response(0) ||
        !send(hid, set_npad_styles) || !response(0) || !send(hid, get_npad_styles) || !response(0, 7) ||
        reply[8] != 0x1f ||
        !send(hid, get_style_event) || !response(0, 0x80000004) || reply[2] != 2 || !reply[3]) {
        return Failure("HID Npad initialization must validate the applet and controller list and return a copied event");
    }
    const auto handheld_event = reply[3];
    const auto poll_style = [&](std::uint32_t handle, bool ready) {
        return context->write(context->state, cpu->sp - 16, &handle, sizeof(handle)) &&
               poll_event(ready ? 0 : 0xea01);
    };
    auto player_request = get_style_event;
    player_request[12] = 0;
    if (!poll_style(handheld_event, true) || !with_handle(0x17, handheld_event, 0) ||
        !send(hid, player_request) || !response(0, 0x80000004) || !reply[3]) {
        return Failure("HID style events must report the initial state and support ResetSignal");
    }
    const auto player_event = reply[3];
    if (!poll_style(player_event, true) || !with_handle(0x17, player_event, 0) ||
        !send(hid, set_npad_styles) || !response(0) || !poll_style(handheld_event, false)) {
        return Failure("An unchanged style must leave its update event cleared");
    }
    constexpr std::array<std::uint32_t, 2> devices{0x2004, 0x12004};
    constexpr std::array<float, 8> vibration{0.5f, 160, 0.25f, 320, 0, 160, 0, 320};
    const auto values_address = npad_ids_address + sizeof(devices);
    const auto values_descriptor = static_cast<std::uint32_t>(sizeof(vibration) << 16 |
        ((values_address >> 32) & 0xf) << 12 | ((values_address >> 36) & 0x3f) << 6 | 1);
    std::array<std::uint32_t, 16> batch{
        0x00020006, 10, x_descriptor, static_cast<std::uint32_t>(npad_ids_address),
        values_descriptor, static_cast<std::uint32_t>(values_address), 0, 0, kSfci, 1, 206, 0, 1, 0, 0,
    };
    if (!context->write(context->state, values_address, vibration.data(), sizeof(vibration)) ||
        !rejected(hid, batch, 0x1c01) ||
        !context->write(context->state, npad_ids_address, devices.data(), sizeof(devices)) ||
        !send(hid, batch) || !response(0)) {
        return Failure("HID must validate the actuator handles in a two-buffer vibration batch");
    }
    const std::array<std::uint32_t, 19> batch_with_pid{
        0x00020006, 0x8000000a, 1, 0, 0, x_descriptor, static_cast<std::uint32_t>(npad_ids_address),
        values_descriptor, static_cast<std::uint32_t>(values_address), 0, 0, 0, kSfci, 1, 206, 0, 1, 0, 0,
    };
    if (!rejected(hid, batch_with_pid, 0x1c01)) {
        return Failure("SendVibrationValues takes an applet ID without a PID descriptor");
    }
    batch[12] = 2;
    if (!send(hid, batch) || !response(0x415)) {
        return Failure("HID must validate the vibration batch applet ID");
    }
    batch[12] = 1;
    batch[4] = values_descriptor - (16u << 16);
    if (!rejected(hid, batch, 0x1c01)) {
        return Failure("Each handle needs exactly one vibration value");
    }
    batch[4] = values_descriptor & ~1u;
    if (!rejected(hid, batch, 0x1c01)) {
        return Failure("Vibration value buffers must use pointer index one");
    }
    batch[4] = (sizeof(vibration) << 16) | 1;
    batch[5] = 0;
    if (!rejected(hid, batch, 0xd401)) {
        return Failure("Headless vibration must still validate the value buffer is readable");
    }
    auto create_resource = kRegister;
    create_resource[12] = 1;  // The boot process's default applet resource user ID.
    if (!send(hid, create_resource) || !moved()) {
        return Failure("HID must create the current applet's resource session");
    }
    const auto resource = reply[3];
    if (!send(resource, kGetLanguage) || !response(0, 0x80000004) || reply[2] != 2 || reply[3] == 0) {
        return Failure("HID must return shared memory through a copied handle");
    }
    const auto shared = reply[3];
    std::uint8_t hid_byte = 1;
    std::array<std::uint32_t, 2> hold{};
    auto set_hold = activate_npad;
    set_hold[10] = 120;
    set_hold[12] = 1;  // Applet resource user ID.
    set_hold[14] = 1;  // Horizontal orientation.
    auto get_hold = kRegister;
    get_hold[10] = 121;
    get_hold[12] = 1;
    constexpr std::uint64_t player_one = 0x9a00, handheld = 0x31a00;
    const auto check_word = [&](std::uint64_t offset, std::uint32_t expected) {
        std::uint32_t actual;
        return context->read(context->state, mapped_address + offset, &actual, sizeof(actual)) && actual == expected;
    };
    if (!map_shared(0x13, shared, 0x40000, 3, 0xd801) || !map_shared(0x13, shared, 0x40000, 1, 0) ||
        !context->read(context->state, mapped_address, &hid_byte, sizeof(hid_byte)) || hid_byte != 0 ||
        !check_word(player_one, 0) || !check_word(handheld, 2) ||
        !check_word(handheld + 0x378 + 0x20, 2) || !check_word(handheld + 0x1408 + 0x20, 2) ||
        !check_word(handheld + 0x378 + 0x18, 1) || !check_word(handheld + 0x378 + 0x28, 1) ||
        !check_word(handheld + 0x378 + 0x30, 0) || !check_word(handheld + 0x378 + 0x48, 0x15) ||
        !check_word(handheld + 0x1408 + 0x48, 0x15) ||
        !context->read(context->state, mapped_address + 0x3e208, hold.data(), sizeof(hold)) ||
        hold != decltype(hold){0, 1} || !send(hid, set_hold) || !response(0) ||
        !send(hid, get_hold) || !response(0, 8) || reply[8] != 1 || reply[9] != 0 ||
        !context->read(context->state, mapped_address + 0x3e208, hold.data(), sizeof(hold)) ||
        hold != decltype(hold){1, 1} ||
        context->write(context->state, mapped_address, &hid_byte, sizeof(hid_byte))) {
        return Failure("HID shared memory must expose one connected, neutral handheld pad and map read-only");
    }
    const BiwaPadState pressed{0x401, {-32767, 123, 456, 32767}}, released{};
    if (!context->publish_npad || !context->publish_npad(context->state, &pressed) ||
        !check_word(handheld + 0x378 + 0x10, 1) || !check_word(handheld + 0x378 + 0x18, 2) ||
        !check_word(handheld + 0x378 + 0x50, 4) || !check_word(handheld + 0x378 + 0x58, 2) ||
        !check_word(handheld + 0x378 + 0x60, 0x401) || !check_word(handheld + 0x378 + 0x68, 0xffff8001) ||
        !check_word(handheld + 0x1408 + 0x74, 32767) ||
        !map_shared(0x14, shared, 0x40000, 0, 0) || !map_shared(0x13, shared, 0x40000, 1, 0) ||
        !check_word(handheld + 0x1408 + 0x60, 0x401)) {
        return Failure("Live HID input must reach the handheld and SystemExt rings and survive remapping");
    }
    for (unsigned i = 0; i < 16; ++i) {
        if (!context->publish_npad(context->state, &released)) return Failure("HID release failed");
    }
    if (!check_word(handheld + 0x378 + 0x10, 0) || !check_word(handheld + 0x378 + 0x18, 17) ||
        !check_word(handheld + 0x378 + 0x28, 18) || !check_word(handheld + 0x378 + 0x30, 0) ||
        !check_word(handheld + 0x1408 + 0x38, 0) || !check_word(handheld + 0x1408 + 0x60, 0x401)) {
        return Failure("HID history must wrap, release the stick and retain the previous press");
    }
    auto disconnect = activate_npad;
    disconnect[10] = 107;
    for (const auto id : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 0x20u}) {
        disconnect[12] = id;
        if (!send(hid, disconnect) || !response(0) || !check_word(handheld, 2) ||
            !poll_style(handheld_event, false)) return Failure("DisconnectNpad must preserve the rail controllers");
    }
    disconnect[12] = 8;
    if (!rejected(hid, disconnect, 0x1c01)) return Failure("DisconnectNpad must reject invalid IDs");
    // Walk the same 17 records the SDK can inspect, including the wrapped tail.
    for (unsigned i = 0; i < 17; ++i) {
        const auto number = i == 0 ? 18u : i + 1;
        for (const auto ring : {0x378u, 0x1408u}) {
            const auto record = handheld + ring + 0x20 + i * 0x30;
            if (!check_word(record, number * 2) || !check_word(record + 8, number)) {
                return Failure("Each published Npad record needs an even guard and a consecutive sample number");
            }
        }
    }
    open_controller[10] = 11;  // GetLibraryAppletCreator.
    if (!send(applet, open_controller) || reply[4] != 1 || reply[10] != 0 || !reply[12]) {
        return Failure("A library applet creator must be available on the application proxy");
    }
    const auto creator = reply[12];
    const auto exercise_controller = [&](std::uint32_t expected_id, bool single, bool compatible) {
        std::array<std::uint32_t, 18> create{
            6, 16, 0, 0, 0x00200001, creator, 0, 0, kSfci, 1, 3, 0, 0xc, 0, 1, 0,
        };
        auto unknown = create;
        unknown[12] = 0x7f;
        if (!rejected(applet, unknown, 0xfe01) || !send(applet, create) || reply[4] != 1 || !reply[12]) {
            return false;
        }
        const auto accessor = reply[12];
        auto message = kDomainGetLanguage;
        message[5] = accessor;
        const auto command = [&](unsigned id) {
            message[10] = id;
            return send(applet, message);
        };
        if (!read_event(accessor, 0)) {
            return false;
        }
        const auto changed = reply[3];
        const auto close = [&](unsigned id) {
            auto packet = kDomainCloseObject;
            packet[5] = id;
            return send(applet, packet) && domain_response(0);
        };
        std::array<std::uint32_t, 15> push{
            6, 13, 0, 0, 0x00100101, accessor, 0, 0, kSfci, 1, 100, 0, applet_self,
        };
        auto truncated = push;
        truncated[1] = 12;
        message[10] = 10;
        if (!context->write(context->state, cpu->sp - 16, &changed, sizeof(changed)) || !poll_event(0xea01) ||
            !rejected(applet, message, 0xfa01) || !rejected(applet, push, 0x1c01) ||
            !rejected(applet, truncated, 0x1c01)) {
            return false;
        }
        const auto data = cpu->sp - 0x800;
        const auto store = [&](std::span<const std::uint32_t> words) {
            const auto size = static_cast<std::uint32_t>(words.size_bytes());
            const std::array<std::uint32_t, 16> allocate{
                6, 14, 0, 0, 0x00180001, creator, 0, 0, kSfci, 1, 10, 0, size, 0,
            };
            if (!send(applet, allocate) || reply[4] != 1 || !reply[12]) {
                return false;
            }
            auto open = kDomainGetLanguage;
            open[5] = reply[12];
            push[12] = reply[12];
            if (!send(applet, open) || reply[4] != 1 || !reply[12]) {
                return false;
            }
            const auto writer = reply[12];
            std::array<std::uint32_t, 21> write{
                0x00110006, 14, 0, 0, 0, 0, 0, 0, 0x00180001, writer, 0, 0, kSfci, 1, 10, 0,
            };
            const auto descriptor = BindReceive(std::array<std::uint32_t, 5>{}, data, size);
            std::copy_n(descriptor.begin() + 2, 3, write.begin() + 4);
            auto overflow = write;
            overflow[16] = 1;
            return context->write(context->state, data, words.data(), size) &&
                   send(applet, overflow) && domain_response(0xee01) &&
                   send(applet, write) && domain_response(0) && close(writer) &&
                   send(applet, push) && domain_response(0) && close(open[5]) && rejected(applet, push, 0x1c01);
        };
        const std::array<std::uint32_t, 8> common{1, 0x20, 9};
        const std::array<std::uint32_t, 5> config{0x14, 0x430, 0, 7, 1};
        const std::array<std::uint32_t, 0x430 / 4> args{0x01010101, single ? 0x101u : 1u};
        const std::array<std::uint32_t, 22> options{6, 20, 0, 0, 0x00300001, accessor, 0, 0, kSfci, 1, 90};
        if (!store(common) || !store(config) || !store(args) || !send(applet, options) || !domain_response(0)) {
            return false;
        }
        if (!compatible) {
            return rejected(applet, message, 0xfe01) && poll_event(0xea01) &&
                   with_handle(kCloseHandle, changed, 0) && close(accessor);
        }
        if (!command(10) || !domain_response(0) || !poll_event(0) || !with_handle(0x17, changed, 0) ||
            !poll_event(0xea01) || !with_handle(kCloseHandle, changed, 0) || !command(30) || !domain_response(0) ||
            !command(101) || reply[4] != 1 || !reply[12]) {
            return false;
        }
        auto open = kDomainGetLanguage;
        open[5] = reply[12];
        if (!rejected(applet, message, 0xfa01) || !close(accessor) ||
            !send(applet, open) || reply[4] != 1 || !reply[12]) {
            return false;
        }
        auto read = read_user;
        read[9] = reply[12];
        std::array<std::uint32_t, 3> result{};
        return close(open[5]) && send(applet, BindReceive(read, data, sizeof(result))) && domain_response(0) &&
               context->read(context->state, data, result.data(), sizeof(result)) &&
               result == decltype(result){1, expected_id, 0} && close(read[9]);
    };
    if (!exercise_controller(0x20, true, true) || !exercise_controller(0, false, false)) {
        return Failure("Controller support must select handheld only in single mode and signal completion once");
    }
    if (!poll_style(handheld_event, false) || !poll_style(player_event, false)) {
        return Failure("Button and stick samples must not signal a controller style change");
    }
    // Park a second guest on the cleared event. No polling SVC or join may
    // refresh the scheduler between the style change and the notification.
    auto& wait = *static_cast<StyleWait*>(context->port_data);
    cpu->x[1] = context->base + 0x40;
    cpu->x[2] = cpu->sp - 32;
    cpu->x[3] = cpu->sp - 0x4000;
    cpu->x[4] = 44;
    cpu->x[5] = UINT64_MAX - 1;
    if (!context->write(context->state, cpu->x[2], &handheld_event, sizeof(handheld_event)) ||
        !invoke(8, 0) || !with_handle(9, cpu->x[1], 0) || !wait.started.try_acquire_for(std::chrono::seconds(3))) {
        return Failure("Failed to start HID waiter");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    set_npad_styles[12] = 1;
    if (!send(hid, set_npad_styles) || !response(0) || !wait.notified.try_acquire_for(std::chrono::seconds(3))) {
        return Failure("Changing controller style must wake a guest already waiting on the old style");
    }
    if (!poll_style(handheld_event, true) || !poll_style(player_event, true) ||
        !with_handle(0x17, handheld_event, 0) || !with_handle(0x17, player_event, 0) ||
        !check_word(handheld, 0) || !check_word(handheld + 0x378 + 0x18, 0) ||
        !check_word(player_one, 1) || !check_word(player_one + 0x28 + 0x48, 1)) {
        return Failure("HID must update existing mappings when the supported style changes to FullKey");
    }
    if (!context->publish_npad(context->state, &pressed) || !check_word(player_one + 0x28 + 0x60, 0x401) ||
        !check_word(player_one + 0x28 + 0x20, 38) || !check_word(player_one + 0x1408 + 0x50, 40) ||
        !check_word(player_one + 0x28 + 0x28, 19) || !check_word(player_one + 0x1408 + 0x58, 20) ||
        !check_word(player_one + 0x1408 + 0x78, 1) || !check_word(handheld + 0x378 + 0x60, 0)) {
        return Failure("HID must restart input history on FullKey without updating the retired slot");
    }
    if (!exercise_controller(0, false, true) || !with_handle(kCloseHandle, applet, 0)) {
        return Failure("Controller support must return Player 1 for a compatible FullKey pad");
    }
    disconnect[12] = 0;
    if (!send(hid, disconnect) || !response(0) || !check_word(player_one, 0) ||
        !poll_style(player_event, true) || !with_handle(0x17, player_event, 0) ||
        !send(hid, set_npad_styles) || !response(0) || !check_word(player_one, 0) ||
        !poll_style(player_event, false) || !send(hid, activate_npad) || !response(0) ||
        !check_word(player_one, 1) || !poll_style(player_event, true) || !with_handle(0x17, player_event, 0)) {
        return Failure("The virtual FullKey pad must remain detached until Npad reactivation");
    }
    set_npad_styles[12] = 4;
    if (!send(hid, set_npad_styles) || !response(0) || !check_word(player_one, 0) ||
        !poll_style(handheld_event, false) || !poll_style(player_event, true) ||
        !with_handle(kCloseHandle, handheld_event, 0) || !with_handle(kCloseHandle, player_event, 0) ||
        !map_shared(0x14, shared, 0x40000, 0, 0) || context->read(context->state, mapped_address, &hid_byte, sizeof(hid_byte)) ||
        !with_handle(kCloseHandle, shared, 0) || !with_handle(kCloseHandle, resource, 0) || !with_handle(kCloseHandle, hid, 0)) {
        return Failure("HID must disconnect the pad when its style is excluded and allow explicit unmapping");
    }

    if (!send(manager, kTipcGetSet) || !tipc_response(0x11, 0, true)) {
        return Failure("TIPC GetServiceHandle must use the existing CMIF registration and return a moved handle");
    }
    const auto tipc_settings = reply[3];
    auto cmif_detach = kRegister;
    cmif_detach[10] = 4;
    auto tipc_missing = kTipcGetSet;
    tipc_missing[2] = missing_service[8];
    if (!send(manager, kTipcDetach) || !tipc_response(0x14, 0) ||
        !send(manager, kGetSet) || !response(0x415) ||
        !send(manager, kTipcRegister) || !tipc_response(0x10, 0) ||
        !send(manager, tipc_missing) || !tipc_response(0x11, 0xe15) ||
        !send(manager, cmif_detach) || !response(0) ||
        !send(manager, kTipcGetSet) || !tipc_response(0x11, 0x415)) {
        return Failure("CMIF and TIPC must share registration and detach state on the manager session");
    }
    auto unknown_command = kGetLanguage;
    unknown_command[6] = 99;
    if (settings == manager || tipc_settings == manager || settings == tipc_settings ||
        !rejected(manager, kTipcClose, 0xf601) || !rejected(manager, kGetSet, 0xf601) ||
        !with_handle(kCloseHandle, manager, 0) ||
        !rejected(manager, kGetSet, 0xe401) || !send(settings, unknown_command) || !response(0x1ba0a) ||
        !send(UINT64_C(0xabcd00000000) | settings, kGetLanguage) || !response(0, 8) ||
        reply[8] != 0x442d6564 || reply[9] != 0x45 ||  // de-DE, zero-padded.
        !rejected(tipc_settings, kTipcClose, 0xfe01) ||
        !send(tipc_settings, kGetLanguage) || !response(0, 8) || reply[8] != 0x442d6564 || reply[9] != 0x45) {
        return Failure("A moved settings session must survive the manager handle and return the configured language");
    }

    constexpr std::uint64_t english_us = UINT64_C(0x53552d6e65);
    constexpr std::uint64_t portuguese_br = UINT64_C(0x52422d7470);
    std::array<std::uint64_t, 20> languages;
    languages.fill(UINT64_MAX);
    const auto list_address = cpu->sp - sizeof(languages) - 16;
    const auto read_languages = [&] {
        return context->read(context->state, list_address, languages.data(), sizeof(languages));
    };
    auto invalid_language = kMakeLanguage;
    invalid_language[8] = 18;
    auto without_descriptor = kGetLanguage;
    without_descriptor[6] = 5;
    if (!context->write(context->state, list_address, languages.data(), sizeof(languages)) ||
        !send(settings, kGetLanguages) || !response(0, 7) || reply[8] != 0 ||
        !rejected(settings, without_descriptor, 0x1c01) ||
        !send(settings, BindReceive(kGetLanguages, list_address, 19)) || !response(0, 7) || reply[8] != 2 ||
        !read_languages() || languages[0] != 0x616a || languages[1] != english_us || languages[2] != UINT64_MAX ||
        !send(settings, BindReceive(kGetLanguages, list_address, sizeof(languages))) ||
        !response(0, 7) || reply[8] != 18 || !read_languages() ||
        languages[17] != portuguese_br || languages[18] != UINT64_MAX || languages[19] != UINT64_MAX ||
        !send(settings, kGetLanguageCount) || !response(0, 7) || reply[8] != 18 ||
        !send(settings, kMakeLanguage) || !response(0, 8) || reply[8] != 0x422d7470 || reply[9] != 0x52 ||
        !send(settings, invalid_language) || !response(0x4e269)) {
        return Failure("Settings must write whole language codes and return a count bounded by the receive buffer");
    }
    const auto written_languages = languages;
    const auto unsupported_buffer = BindReceive(kGetLanguages, list_address, sizeof(languages), 1);
    auto extra_buffer = unsupported_buffer;
    extra_buffer[0] = 0x02000004;
    if (!rejected(settings, unsupported_buffer, 0xfe01) || !rejected(settings, extra_buffer, 0xfe01) ||
        !rejected(settings, BindReceive(kGetLanguages, context->base, 8), 0xd401) ||
        !rejected(settings, BindReceive(kGetLanguages, cpu->sp - 144, 152), 0xd401) ||
        !rejected(settings, BindReceive(kGetLanguages, buffer + 8, 16), 0xd401) ||
        !rejected(settings, BindReceive(kGetLanguages, list_address, UINT64_C(0x100000010)), 0xd401) ||
        !rejected(settings, BindReceive(kGetLanguages, list_address | (UINT64_C(1) << 40), 16), 0xd401) ||
        !read_languages() || languages != written_languages) {
        return Failure("Receive descriptors must validate the full address and size before writing guest memory");
    }

    if (!send(settings, kCopyFromDomain) || !response(0x3d60b) ||
        !send(settings, kConvertToDomain) || !response(0, 7) || reply[8] == 0) {
        return Failure("CMIF conversion must return a nonzero root ID in a plain control reply");
    }
    const auto root = reply[8];
    if (!send(tipc_settings, kConvertToDomain) || !response(0, 7) || reply[8] == 0 || reply[8] == root) {
        return Failure("Separate domain sessions must have distinct root object IDs");
    }
    const auto other_root = reply[8];
    auto domain_language = kDomainGetLanguage;
    domain_language[5] = root;
    auto invalid_domain = domain_language;
    invalid_domain[4] = 0x00140001;  // The declared CMIF data extends past the HIPC data.
    const std::array<std::uint32_t, 15> objects{
        4, 13, 0, 0, 0x00100101, root, 0, 0, kSfci, 0, 0, 0, root,
    };
    auto close_object = kDomainCloseObject;
    close_object[5] = other_root;
    if (!rejected(settings, kGetLanguage, 0x1c01) || !rejected(settings, invalid_domain, 0x1c01) ||
        !rejected(settings, objects, 0xfe01) ||
        !send(settings, kConvertToDomain) || !response(0x60a) ||
        !send(settings, close_object) || !domain_response(0x20a0a) ||
        !send(tipc_settings, domain_language) || !domain_response(0x20a0a) ||
        !send(settings, domain_language) || !domain_response(0, 12) || reply[12] != 0x442d6564 || reply[13] != 0x45) {
        return Failure("The CMIF domain envelope must bound the command and route only the selected root");
    }
    languages.fill(UINT64_MAX);
    auto domain_list = BindReceive(kDomainGetLanguages, list_address, 16);
    domain_list[9] = other_root;
    if (!context->write(context->state, list_address, languages.data(), sizeof(languages)) ||
        !send(settings, domain_list) || !domain_response(0x20a0a) ||
        !read_languages() || languages[0] != UINT64_MAX) {
        return Failure("A request for another domain's root must leave the receive buffer untouched");
    }
    domain_list[9] = root;
    if (!send(settings, domain_list) || !domain_response(0, 11) || reply[12] != 2 ||
        !read_languages() || languages[0] != 0x616a || languages[1] != english_us || languages[2] != UINT64_MAX) {
        return Failure("Receive descriptors must align and route a CMIF domain command correctly");
    }

    auto copy_from_domain = kCopyFromDomain;
    copy_from_domain[8] = root;
    if (!send(settings, copy_from_domain) || !response(0, 0x80000004) || reply[2] != 0x20 || reply[3] == 0 ||
        reply[3] == settings || reply[3] == tipc_settings) {
        return Failure("CopyFromCurrentDomain must transfer a separate plain settings session");
    }
    const auto copy = reply[3];
    close_object[5] = root;
    if (!send(settings, close_object) || !domain_response(0) ||
        !send(settings, domain_language) || !domain_response(0x20a0a) ||
        !send(settings, copy_from_domain) || !response(0x3d80b) ||
        !send(settings, kConvertToDomain) || !response(0x60a) ||
        !send(settings, kQueryBuffer) || !response(0, 7) ||
        !send(copy, kGetLanguage) || !response(0, 8) || reply[8] != 0x442d6564 || reply[9] != 0x45 ||
        !with_handle(kCloseHandle, copy, 0)) {
        return Failure("Closing the root must leave the session controls and a copied handle usable");
    }
    domain_language[5] = other_root;
    if (!send(tipc_settings, domain_language) || !domain_response(0, 12) ||
        reply[12] != 0x442d6564 || reply[13] != 0x45 || !with_handle(kCloseHandle, tipc_settings, 0)) {
        return Failure("Closing one domain root must leave the other session's root usable");
    }

    if (!rejected(settings, kCmifClose, 0xf601) || !rejected(settings, kGetLanguage, 0xf601) ||
        !with_handle(kCloseHandle, settings, 0) || !with_handle(kCloseHandle, settings, 0xe401) ||
        !rejected(settings, kGetLanguage, 0xe401) ||
        !with_handle(kCloseHandle, biwa::runtime::kCurrentThreadHandle, 0xe401) ||
        !with_handle(kCloseHandle, bootstrap_handle, 0)) {
        return Failure("Closing either end of a session must invalidate it without releasing unrelated handles");
    }
    cpu->x[1] = bootstrap_handle;
    if (!invoke(kGetThreadId, 0xe401)) {
        return Failure("The closed bootstrap handle must no longer identify the thread");
    }
    cpu->x[1] = biwa::runtime::kCurrentThreadHandle;
    if (!invoke(kGetThreadId, 0) || cpu->x[1] != 1) {
        return Failure("The current-thread pseudo-handle must remain usable");
    }

    std::array<std::uint32_t, 64> sessions{};
    for (auto& session : sessions) {
        if (!connect(name_address, 0)) {
            return Failure("Valid session slots should be available after closing earlier handles");
        }
        session = static_cast<std::uint32_t>(cpu->x[1]);
    }
    const auto registered = sessions.front();
    std::uint32_t preserved = 0;
    if (!connect(name_address, 0xd201) || !send(registered, kRegister) || !response(0) ||
        !send(registered, kTipcGetSet) || !tipc_response(0x11, 0xd201) ||
        !with_handle(kCloseHandle, sessions.back(), 0) ||
        !send(registered, kGetSet) || !response(0, 0x80000004) || reply[3] <= sessions.back() ||
        !rejected(sessions.back(), kGetSet, 0xe401) ||
        !context->read(context->state, buffer + sizeof(reply), &preserved, sizeof(preserved)) || preserved != marker) {
        return Failure("Exhausted sessions must recover without reusing a stale handle or touching adjacent TLS bytes");
    }
    return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
}

BiwaNsoResult ExerciseFilesystem(BiwaCpu* cpu, BiwaNsoContext* context) {
    constexpr std::array name{'s', 'm', ':', '\0'};
    constexpr std::array<std::uint32_t, 12> get_fsp{4, 10, 0, 0, kSfci, 0, 1, 0, 0x2d707366, 0x00767273, 0, 0};
    constexpr std::array<std::uint32_t, 15> initialize{4, 0x8000000a, 1, 0, 0, 0, 0, 0, kSfci, 0, 1, 0, 0, 0, 0};
    constexpr std::array<std::uint32_t, 10> open{4, 8, 0, 0, kSfci, 0, 200, 0, 0, 0};
    constexpr std::array<std::uint32_t, 10> get_size{4, 8, 0, 0, kSfci, 0, 4, 0, 0, 0};
    const auto fs_result = [](std::uint32_t description) { return (description << 9) | 2; };
    const auto buffer = cpu->tpidrro_el0;
    const auto name_address = cpu->sp - name.size();
    std::array<std::uint32_t, 14> reply{};
    const auto send = [&](std::uint64_t handle, std::span<const std::uint32_t> words, std::uint32_t transport = 0) {
        cpu->x[0] = handle;
        return context->write(context->state, buffer, words.data(), words.size_bytes()) &&
               biwa_nso_svc(cpu, context, kSendSyncRequest) == BIWA_NSO_OK && cpu->x[0] == transport &&
               context->read(context->state, buffer, reply.data(), sizeof(reply));
    };
    const auto close = [&](std::uint32_t handle) {
        cpu->x[0] = handle;
        return biwa_nso_svc(cpu, context, kCloseHandle) == BIWA_NSO_OK && cpu->x[0] == 0;
    };
    const auto moved = [&] {
        return reply[1] == 0x80000004 && reply[2] == 0x20 && reply[3] != 0 && reply[4] == kSfco && reply[6] == 0;
    };
    cpu->x[1] = name_address;
    if (!context->write(context->state, name_address, name.data(), name.size()) ||
        biwa_nso_svc(cpu, context, kConnectToNamedPort) != BIWA_NSO_OK || cpu->x[0] != 0) {
        return Failure("The filesystem test requires a service manager session");
    }
    const auto manager = cpu->x[1];
    if (!send(manager, kRegister) || reply[6] != 0 || !send(manager, get_fsp) || !moved()) {
        return Failure("SM must return a CMIF session for fsp-srv");
    }
    const auto fs = reply[3];
    if (!send(fs, open) || reply[6] != fs_result(6902) || !send(fs, initialize) || reply[6] != 0) {
        return Failure("fsp-srv must register the current process before opening its storage");
    }
    const auto path_address = cpu->sp - 0x800;
    constexpr char path[0x301] = "/unmounted.nsp";
    const auto path_desc = static_cast<std::uint32_t>((sizeof(path) << 16) | (((path_address >> 32) & 0xf) << 12) |
                                                      (((path_address >> 36) & 0x3f) << 6));
    const auto path_low = static_cast<std::uint32_t>(path_address);
    const std::array<std::uint32_t, 13> open_path{0x00010004, 9, path_desc, path_low, kSfci, 0, 0, 0, 0};
    std::array<std::uint32_t, 16> with_alias{0x00110004, 9, path_desc, path_low, 0, 0, 0, 0, kSfci, 0, 0, 0, 0};
    const auto alias = BindReceive(with_alias, path_address, 8);
    // Move the alias descriptor after the X descriptor. Their order controls CMIF alignment.
    std::copy_n(alias.begin() + 2, 3, with_alias.begin() + 4);
    auto bad_alias = with_alias;
    bad_alias[6] |= 1u << 20;
    auto bad_pointer = open_path;
    bad_pointer[2] |= 1u << 11;
    constexpr std::array<std::uint32_t, 2> oversized{0x00ff0004, 9};
    if (!context->write(context->state, path_address, path, sizeof(path)) ||
        !send(fs, open_path) || reply[6] != fs_result(1002) || !send(fs, bad_pointer, 0xd401) ||
        !send(fs, with_alias, 0x1c01) || !send(fs, bad_alias, 0xd401) || !send(fs, oversized, 0x1c01)) {
        return Failure("HIPC send descriptors must preserve message alignment and validate their full addresses");
    }
    const auto* image_size = static_cast<const std::uint64_t*>(context->port_data);
    if (!image_size) {
        if (!send(fs, open) || reply[6] != fs_result(1002) || reply[1] != 6) {
            return Failure("fsp-srv must report the missing image without returning a storage session");
        }
        return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
    }
    if (!send(fs, open) || !moved()) {
        return Failure("A plain fsp-srv session must move a storage handle");
    }
    const auto storage = reply[3];
    if (!close(fs) || !send(manager, get_fsp) || !moved()) {
        return Failure("A second filesystem session must open after the first one closes");
    }
    const auto domain = reply[3];
    if (!send(domain, kConvertToDomain) || reply[6] != 0 || reply[8] == 0) {
        return Failure("A filesystem session must convert and return its root ID");
    }
    const auto root = reply[8];
    if (!send(domain, kCloneCurrentObject) || !moved()) {
        return Failure("A cloned domain transport must return a moved handle");
    }
    const auto clone = reply[3];
    const std::array<std::uint32_t, 19> domain_initialize{
        6, 0x8000000e, 1, 0, 0, 0, 0, 0, 0x00180001, root, 0, 0, kSfci, 1, 1, 0, 0, 0,
    };
    auto access_log = kDomainGetLanguage;
    access_log[5] = root;
    access_log[10] = 1005;
    if (!send(clone, domain_initialize) || reply[10] != 0 || !send(domain, access_log) ||
        reply[1] != 11 || reply[10] != 0 || reply[12] != 0) {
        return Failure("The clone and original domain must share filesystem registration");
    }
    const std::array<std::uint32_t, 14> open_child{4, 12, 0, 0, 0x00100001, root, 0, 0, kSfci, 0, 200, 0, 0, 0};
    const auto opened = [&] {
        return reply[1] == 11 && reply[4] == 1 && reply[8] == kSfco && reply[10] == 0 && reply[12] != 0;
    };
    if (!send(domain, open_child) || !opened() || reply[12] == root) {
        return Failure("The domain open reply must contain a child ID after the CMIF output header");
    }
    const auto child = reply[12];
    if (!close(domain) || !send(clone, open_child) || !opened() || reply[12] == root || reply[12] == child) {
        return Failure("Repeated opens must allocate independent storage objects");
    }
    auto close_object = kDomainCloseObject;
    close_object[5] = root;
    const std::array<std::uint32_t, 14> child_size{4, 12, 0, 0, 0x00100001, child, 0, 0, kSfci, 0, 4, 0, 0, 0};
    auto copy_child = kCopyFromDomain;
    copy_child[8] = child;
    if (!send(clone, close_object) || reply[10] != 0 ||
        !send(clone, child_size) || reply[10] != 0 || reply[12] != (*image_size & UINT32_MAX) ||
        reply[13] != (*image_size >> 32) || !send(clone, copy_child) || !moved()) {
        return Failure("Closing the domain root must leave storage children usable and copyable");
    }
    const auto copied = reply[3];
    const auto plain_size = [&](std::uint32_t handle) {
        return send(handle, get_size) && reply[1] == 8 && reply[6] == 0 &&
               reply[8] == (*image_size & UINT32_MAX) && reply[9] == (*image_size >> 32);
    };
    if (!close(clone) || !plain_size(storage) || !plain_size(copied)) {
        return Failure("Moved and copied storage sessions must survive their parent");
    }

    constexpr std::array<std::uint32_t, 17> read{0x01000004, 12, 0, 0, 0, 0, 0, 0, kSfci, 0, 0, 0, 0x44, 0, 4, 0, 0};
    std::array<std::uint32_t, 2> received{UINT32_MAX, UINT32_MAX};
    const auto output = cpu->sp - 32;
    const auto bytes_match = [&] {
        return context->read(context->state, output, received.data(), sizeof(received)) &&
               received[0] == 0x07060504 && received[1] == UINT32_MAX;
    };
    if (!context->write(context->state, output, received.data(), sizeof(received)) ||
        !send(storage, BindReceive(read, output, sizeof(received))) || reply[6] != 0 || !bytes_match()) {
        return Failure("IStorage must fill only the requested bytes in a writable receive buffer");
    }
    if (*image_size > kHighRomfsOffset) {
        auto far_read = BindReceive(read, output, sizeof(received));
        far_read[13] = 1;
        if (!send(copied, far_read) || reply[6] != 0 || !bytes_match()) {
            return Failure("IStorage must preserve offsets above 4 GiB");
        }
    }
    auto outside = BindReceive(read, output, sizeof(received), 1);
    outside[12] = static_cast<std::uint32_t>(*image_size);
    outside[13] = static_cast<std::uint32_t>(*image_size >> 32);
    auto negative = outside;
    negative[12] = negative[13] = UINT32_MAX;
    if (!send(copied, outside) || reply[6] != fs_result(3005) ||
        !send(copied, negative) || reply[6] != fs_result(6061) ||
        !send(copied, BindReceive(read, output, 3)) || reply[6] != fs_result(6062) ||
        !send(copied, BindReceive(read, context->base, 4), 0xd401) || !bytes_match()) {
        return Failure("Invalid IStorage reads must report the error and preserve guest memory");
    }
    outside[14] = 0;
    if (!send(copied, outside) || reply[6] != 0 || !bytes_match()) {
        return Failure("A zero-length read at end of storage must leave the output unchanged");
    }
    constexpr std::uint32_t large_size = 128 * 1024 + 3;
    const auto large_output = output - large_size;
    auto large_read = BindReceive(read, large_output, large_size + 1);
    large_read[14] = large_size;
    const std::byte sentinel{0x66};
    std::byte boundary{};
    std::array<std::byte, 2> tail;
    if (!context->write(context->state, output, &sentinel, 1) ||
        !send(copied, large_read) || reply[6] != 0 ||
        !context->read(context->state, large_output + 64 * 1024, &boundary, 1) || boundary != std::byte{0x5a} ||
        !context->read(context->state, output - 1, tail.data(), tail.size()) ||
        tail != std::array{std::byte{0x5a}, sentinel}) {
        return Failure("IStorage must stream across chunk boundaries and preserve the unrequested tail");
    }
    return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
}

bool CheckIpcTrace(const std::string& lines) {
    std::istringstream events(lines);
    bool service = false;
    bool command = false;
    for (std::string line; std::getline(events, line);) {
        const auto event = nlohmann::json::parse(line);
        if (event.value("issue", "") == "unknown_service") {
            service = event.at("service") == "sm:" && event.at("command") == 1 &&
                      event.at("requested_service") == "fs:" && event.at("service_result") == "0xe15" &&
                      event.at("backtrace").size() >= 1;
        }
        if (event.value("issue", "") == "unknown_command" && event.at("command") == 0x123) {
            command = event.at("service") == "appletOE/ICommonStateGetter" && event.at("protocol") == "cmif" &&
                      event.contains("domain_object") && event.at("backtrace").size() >= 1;
        }
    }
    return service && command;
}

bool CheckRomfsCapture(const std::filesystem::path& nso, const std::filesystem::path& image,
                       const BiwaNsoProgram& program, biwa::runtime::BootOptions options) {
    const auto raw = biwa::nx::OpenFileStorage(image);
    if (!raw) {
        return false;
    }
    const auto input = std::make_shared<LargeRomfs>(*raw);
    const biwa::Sha256Digest identity{42};
    if (biwa::nx::CaptureRomfs(input, image, identity)) {
        return false;
    }
    auto path = image;
    path += ".brfs";
    auto limited = image;
    limited += ".limited.brfs";
    std::filesystem::remove(path);
    std::filesystem::remove(limited);
    constexpr auto raised_limit = 2 * biwa::nx::kRomfsCaptureLimit;
    auto capture = biwa::nx::CaptureRomfs(input, path, identity, raised_limit);
    if (!capture) {
        return false;
    }
    auto image_size = input->Size();
    options.romfs_image.clear();
    options.port_data = &image_size;
    std::ostringstream trace;
    options.trace_output = &trace;
    const auto run = [&](biwa::nx::StoragePtr storage) {
        options.romfs_storage = std::move(storage);
        const auto boot = biwa::runtime::BootNso(nso, program, options);
        options.romfs_storage.reset();
        return boot && boot->result == BIWA_NSO_SUPERVISOR_CALL && boot->svc == biwa::runtime::kSvcExitProcess;
    };
    if (!run(std::move(*capture)) || std::filesystem::file_size(path) >= 144 * 1024 ||
        !trace.str().contains("\"offset\":\"0x100000044\"")) {
        return false;
    }
    auto replay = biwa::nx::ReplayRomfs(path, identity, raised_limit);
    const auto oversized = biwa::nx::ReplayRomfs(path, identity, 128);
    if (!replay || (*replay)->Size() != image_size || biwa::nx::ReplayRomfs(path, biwa::Sha256Digest{}) ||
        oversized || oversized.error().code() != biwa::Errc::kUnsupported) {
        return false;
    }
    const std::array guard{std::byte{0xee}, std::byte{0x55}};
    auto out = guard;
    const auto hole = (*replay)->Read(kHighRomfsOffset + 0x47, out);
    if (hole || hole.error().code() != biwa::Errc::kNotFound || out != guard || !run(std::move(*replay))) {
        return false;
    }
    auto corrupted = biwa::ReadFileBytes(path);
    if (!corrupted || corrupted->empty()) {
        return false;
    }
    corrupted->back() ^= std::byte{1};
    if (!biwa::WriteFileAtomic(path, *corrupted) || biwa::nx::ReplayRomfs(path, identity)) {
        return false;
    }
    auto small = biwa::nx::CaptureRomfs(input, limited, identity, 128);
    if (!small) {
        return false;
    }
    std::array<std::byte, 64> bytes;
    const auto exceeded = (*small)->Read(0x44, bytes);
    small->reset();
    return !exceeded && exceeded.error().code() == biwa::Errc::kUnsupported &&
           std::filesystem::file_size(limited) <= 128 && biwa::nx::ReplayRomfs(limited, identity).has_value();
}

bool CheckPrefixedRomfsCapture(std::filesystem::path path) {
    using biwa::nx::CaptureRomfs;
    using biwa::nx::ReplayRomfs;
    constexpr std::size_t file_start = 0x200;
    const std::vector<std::byte> large(0x10001, std::byte{0x59});
    const auto small = biwa::test::Bytes("nested");
    constexpr auto nested = file_start + 0x10010;
    constexpr auto outside = nested + 16;
    const auto source = biwa::test::BuildRomfs({
        {"shader/large.bin", large},
        {"shader/nested/small.bin", small},
        {"shader-backup/skip.bin", biwa::test::Bytes("outside")},
    });
    const auto storage = biwa::nx::MakeMemoryStorage(source);
    const biwa::Sha256Digest identity{93};
    const std::array<std::string_view, 3> prefixes{"shader", "shader/nested/", "/shader/large.bin"};
    const std::array<std::string_view, 1> missing{"/shader/missing/"}, invalid{"/shader/../"},
        converted{"C:/Program Files/Git/shader/"};
    path += ".prefix.brfs";
    std::filesystem::remove(path);
    if (CaptureRomfs(storage, path, identity, 0x10000, prefixes) || std::filesystem::exists(path) ||
        CaptureRomfs(storage, path, identity, biwa::nx::kRomfsCaptureLimit, missing) ||
        CaptureRomfs(storage, path, identity, biwa::nx::kRomfsCaptureLimit, invalid) ||
        CaptureRomfs(storage, path, identity, biwa::nx::kRomfsCaptureLimit, converted) ||
        std::filesystem::exists(path)) {
        return false;
    }
    biwa::nx::RomfsCaptureSummary summary;
    auto capture = CaptureRomfs(storage, path, identity, biwa::nx::kRomfsCaptureLimit, prefixes, &summary);
    if (!capture || summary.files != 2 || summary.file_bytes != large.size() + small.size() ||
        summary.packed_bytes != std::filesystem::file_size(path)) {
        return false;
    }
    std::vector<std::byte> read(large.size());
    if (!(*capture)->Read(file_start, read) || read != large ||
        std::filesystem::file_size(path) != summary.packed_bytes) {
        return false;
    }
    capture->reset();
    const auto replay = ReplayRomfs(path, identity);
    if (!replay || !(*replay)->Read(file_start, read) || read != large) {
        return false;
    }
    std::array<std::uint64_t, 10> header{};
    if (!(*replay)->Read(0, std::as_writable_bytes(std::span(header)))) {
        return false;
    }
    for (std::size_t i = 1; i < 9; i += 2) {
        auto table = std::span(read).first(header[i + 1]);
        if (!(*replay)->Read(header[i], table) ||
            !std::ranges::equal(table, std::span(source).subspan(header[i], header[i + 1]))) {
            return false;
        }
    }
    auto nested_file = std::span(read).first(small.size());
    const auto skipped = (*replay)->CheckRead(outside, 1);
    if (!(*replay)->Read(nested, nested_file) || !std::ranges::equal(nested_file, small) ||
        skipped || skipped.error().code() != biwa::Errc::kNotFound) {
        return false;
    }
    auto delta = path;
    delta += ".delta";
    std::filesystem::remove(delta);
    const std::array bases{path};
    const auto packed_delta = CaptureRomfs(storage, delta, identity, biwa::nx::kRomfsCaptureLimit,
                                           prefixes, &summary, bases);
    return packed_delta && summary.files == 2 && summary.packed_bytes == 48 && std::filesystem::file_size(delta) == 48;
}

bool CheckLayeredRomfsCapture(const std::filesystem::path& image) {
    using biwa::nx::CaptureRomfs;
    using biwa::nx::ReplayRomfs;
    const auto path = [&](std::string_view suffix) {
        auto result = image;
        result += suffix;
        std::filesystem::remove(result);
        return result;
    };
    const auto base = path(".base.brfs");
    const auto delta = path(".delta.brfs");
    const auto overlap = path(".overlap.brfs");
    const auto wrong = path(".wrong.brfs");
    const auto refused = path(".refused.brfs");
    std::vector<std::byte> data(128);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>(i);
    }
    const auto source = biwa::nx::MakeMemoryStorage(data);
    const biwa::Sha256Digest identity{72};
    std::array<std::byte, 64> read{};
    const auto record = [&](biwa::nx::StoragePtr input, const auto& output, std::uint64_t offset, std::size_t size) {
        const auto capture = CaptureRomfs(std::move(input), output, identity);
        return capture && (*capture)->Read(offset, std::span(read).first(size));
    };
    if (!record(source, base, 16, 32) || !record(source, overlap, 40, 32)) {
        return false;
    }
    const std::array bases{base};
    {
        const auto capture = CaptureRomfs(source, delta, identity, biwa::nx::kRomfsCaptureLimit, {}, nullptr, bases);
        if (!capture || !(*capture)->Read(0, read) || !std::ranges::equal(read, std::span(data).first(64))) {
            return false;
        }
    }
    // The delta contains only [0,16) and [48,64). Replaying can cross both seams in a single read.
    const auto delta_only = ReplayRomfs(delta, identity);
    const std::array layers{base, delta, overlap};
    const auto joined = ReplayRomfs(layers, identity);
    const std::array reversed{overlap, delta, base};
    const auto reversed_join = ReplayRomfs(reversed, identity);
    if (std::filesystem::file_size(delta) != 48 + 2 * 48 + 32 || !delta_only || (*delta_only)->CheckRead(0, 64) ||
        !joined || !(*joined)->Read(0, read) || !std::ranges::equal(read, std::span(data).first(64)) ||
        !(*joined)->CheckRead(0, 72) || (*joined)->CheckRead(0, 73) ||
        !reversed_join || !(*reversed_join)->Read(0, read) || !std::ranges::equal(read, std::span(data).first(64))) {
        return false;
    }
    data[40] ^= std::byte{1};
    const auto different = biwa::nx::MakeMemoryStorage(std::move(data));
    if (!record(different, wrong, 40, 32)) {
        return false;
    }
    const std::array conflicting{base, wrong};
    const auto mismatch = ReplayRomfs(conflicting, identity);
    const auto wrong_base = CaptureRomfs(different, refused, identity, biwa::nx::kRomfsCaptureLimit, {}, nullptr, bases);
    return !mismatch && mismatch.error().code() == biwa::Errc::kCorrupt &&
           !wrong_base && wrong_base.error().code() == biwa::Errc::kCorrupt && !std::filesystem::exists(refused);
}

BiwaNsoResult RequestMissingService(BiwaCpu* cpu, BiwaNsoContext* context) {
    constexpr char name[] = "sm:";
    cpu->x[1] = cpu->sp - sizeof(name);
    if (!context->write(context->state, cpu->x[1], name, sizeof(name)) ||
        biwa_nso_svc(cpu, context, kConnectToNamedPort) != BIWA_NSO_OK || cpu->x[0] != 0) {
        return BIWA_NSO_MEMORY_FAULT;
    }
    const auto handle = cpu->x[1];
    const auto send = [&](std::span<const std::uint32_t> packet) {
        if (!context->write(context->state, cpu->tpidrro_el0, packet.data(), packet.size_bytes())) {
            return BIWA_NSO_MEMORY_FAULT;
        }
        cpu->x[0] = handle;
        return biwa_nso_svc(cpu, context, kSendSyncRequest);
    };
    if (send(kRegister) != BIWA_NSO_OK || cpu->x[0] != 0) {
        return BIWA_NSO_MEMORY_FAULT;
    }
    auto request = kGetSet;
    request[8] = 0x3a7366;  // fs:
    return send(request);
}

}  // namespace

int main(int argc, char** argv) {
    biwa::runtime::ProducerCrops crops;
    biwa::runtime::ProducerCrops::Arguments queue{1, 0x54, 0, 0, 0, 1, 32, 16, 1312, 736};
    if (!crops.Queue(queue) || crops.slots[0].width || crops.slots[1].x != 32 ||
        crops.slots[1].width != 1280 || crops.slots[1].height != 720) return 1;
    queue[8] = 16;
    if (crops.Queue(queue) || crops.slots[1].width != 1280) return 1;
    if (!crops.Queue({1, 0x54}) || crops.slots[1].width || crops.Queue({64, 0x54})) return 1;

    if (argc != 3) {
        return 2;
    }
    const std::filesystem::path font_dir = std::string(argv[2]) + ".fonts";
    std::filesystem::create_directory(font_dir);
    std::filesystem::remove(font_dir / "standard.ttf");
    std::filesystem::remove(font_dir / "korean.bfttf");
    const bool valid_fonts = CheckFontOverrides(font_dir);
    std::filesystem::remove(font_dir / "standard.ttf");
    std::filesystem::remove(font_dir / "korean.bfttf");
    std::filesystem::remove(font_dir);
    if (!valid_fonts) {
        std::cerr << "Shared font overrides must load raw TTF and BFTTF, preserving unspecified faces\n";
        return 1;
    }
    const BiwaNsoBlock entry{0, ExerciseIpc};
    const BiwaNsoBlock blocks[]{entry, {0x40, WaitForStyle}};
    auto program = biwa_nso_program;
    program.blocks = blocks;
    program.block_count = std::size(blocks);
    biwa::runtime::BootOptions options{
        .run_main_initializers = false, .identity = {.thread_handle = 0x10000}, .settings_language_code = "de-DE",
    };
    // Run twice to cover independent process state even when the first run leaves open handles.
    std::ostringstream trace;
    for (int run = 0; run < 2; ++run) {
        StyleWait wait;
        options.port_data = &wait;
        options.trace_output = run == 0 ? &trace : nullptr;
        options.fastmem = run == 1;
        // Exercise real timer shutdown with the same IPC script under TSan.
        options.dump_audio = std::string(argv[2]) + "." +
                             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav";
        const auto boot = biwa::runtime::BootNso(argv[1], program, options);
        if (!boot || boot->result != BIWA_NSO_SUPERVISOR_CALL || boot->svc != biwa::runtime::kSvcExitProcess) {
            std::cerr << "The IPC sequence must reach ExitProcess\n";
            return 1;
        }
        const auto size = std::filesystem::file_size(options.dump_audio);
        std::filesystem::remove(options.dump_audio);
        options.dump_audio.clear();
        if (size < 44 + 960 || (size - 44) % 960 != 0) {
            std::cerr << "The audio clock must flush complete 5 ms stereo blocks before returning\n";
            return 1;
        }
    }
    options.port_data = nullptr;
    program.block_count = 1;
    options.fastmem = false;
    if (!CheckIpcTrace(trace.str())) {
        std::cerr << "The IPC trace must identify missing services and domain commands\n";
        return 1;
    }
    const BiwaNsoBlock missing_entry{0, RequestMissingService};
    program.blocks = &missing_entry;
    std::ostringstream diagnostics;
    auto strict = options;
    strict.strict_ipc = true;
    strict.diagnostic_output = &diagnostics;
    const auto stopped = biwa::runtime::BootNso(argv[1], program, strict);
    if (!stopped || stopped->result != BIWA_NSO_HOST_CALLBACK_FAILED || stopped->svc != kSendSyncRequest ||
        !diagnostics.str().contains("sm: command 0x1 (1) for \"fs:\"") ||
        !diagnostics.str().contains("Guest backtrace")) {
        std::cerr << "Strict IPC must stop and report the missing service\n";
        return 1;
    }
    program.blocks = &entry;
    const std::array<std::string_view, 3> invalid_codes{"", "abcdefgh", std::string_view("a\0b", 3)};
    for (const auto code : invalid_codes) {
        options.settings_language_code = code;
        const auto boot = biwa::runtime::BootNso(argv[1], program, options);
        if (boot || boot.error().code() != biwa::Errc::kInvalidArgument) {
            std::cerr << "Invalid settings language code accepted\n";
            return 1;
        }
    }
    const BiwaNsoBlock filesystem_entry{0, ExerciseFilesystem};
    program.blocks = &filesystem_entry;
    options.settings_language_code = "en-US";
    auto romfs = biwa::ReadFileBytes(argv[1]);
    if (!romfs) {
        return 1;
    }
    romfs->resize(192 * 1024, std::byte{0x5a});
    if (!biwa::WriteFileAtomic(argv[2], *romfs)) {
        return 1;
    }
    std::uint64_t image_size = romfs->size();
    std::ostringstream missing_image_trace;
    for (const bool has_image : {false, true}) {
        options.romfs_image = has_image ? std::filesystem::path(argv[2]) : std::filesystem::path{};
        options.port_data = has_image ? &image_size : nullptr;
        options.trace_output = has_image ? nullptr : &missing_image_trace;
        const auto boot = biwa::runtime::BootNso(argv[1], program, options);
        if (!boot || boot->result != BIWA_NSO_SUPERVISOR_CALL || boot->svc != biwa::runtime::kSvcExitProcess) {
            std::cerr << "The filesystem sequence must reach ExitProcess\n";
            return 1;
        }
    }
    if (!missing_image_trace.str().contains("\"issue\":\"missing_romfs\"")) {
        std::cerr << "The IPC trace must identify the missing RomFS request\n";
        return 1;
    }
    options.romfs_image /= "romfs.bin";  // The configured path already names a file.
    const auto missing = biwa::runtime::BootNso(argv[1], program, options);
    if (missing || !missing.error().message().contains("romfs.bin")) {
        std::cerr << "Boot must report an unreadable configured RomFS image\n";
        return 1;
    }
    if (!CheckRomfsCapture(argv[1], argv[2], program, options)) {
        std::cerr << "RomFS capture and replay must preserve sparse reads, identity, and the byte limit\n";
        return 1;
    }
    if (!CheckPrefixedRomfsCapture(argv[2])) {
        std::cerr << "RomFS prefix packing must capture files and metadata, deduplicate reads, and enforce the limit\n";
        return 1;
    }
    if (!CheckLayeredRomfsCapture(argv[2])) {
        std::cerr << "Layered RomFS must omit covered reads and reject conflicting captures\n";
        return 1;
    }
    return 0;
}
