// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <span>
#include <sstream>
#include <string_view>
#include <tuple>

#include "biwa/core/file.h"
#include "../src/graphics/src/player.h"
#include "../src/graphics/src/host1x.h"
#include "../src/graphics/src/block_linear.h"
#include "../src/graphics/src/vp9.h"
#include "../third_party/libvpx/vp9_defaults.h"
#include "../src/graphics/src/disk_cache.h"
#include "biwa/graphics/nvn.h"
#include "biwa/runtime/memory.h"
#include "support/maxwell_compute.h"
#include "support/maxwell_sampled.h"
#include "support/vp9_ivf.h"

namespace {

using biwa::graphics::NvnFrame;
using biwa::runtime::GuestAccess;
using biwa::runtime::GuestMemory;

constexpr std::uint64_t kMemory = 0x10000;
constexpr std::uint64_t kSlots = 0x20000;
constexpr std::uint64_t kReadOnly = 0x30000;
constexpr std::uint64_t kDevice = kMemory + 0x1000;
constexpr std::uint64_t kQueue = kMemory + 0x4000;
constexpr std::uint64_t kWindow = kMemory + 0x6000;
constexpr std::uint64_t kCommand = kMemory + 0x6180;
constexpr std::uint64_t kTexture = kMemory + 0x6220;
constexpr std::uint64_t kPool = kMemory + 0x6300;
constexpr std::uint64_t kBuffer = kMemory + 0x6400;
constexpr std::uint64_t kPoolStorage = kMemory + 0x9000;
constexpr std::uint64_t kPoolSize = 0x4000;
constexpr std::uint64_t kSecondStorage = 0x40000;
constexpr std::uint64_t kSecondSize = 0x6000;
constexpr std::uint64_t kShaderStorage = 0x50000;
constexpr std::uint64_t kResourceStorage = UINT64_C(0x5100000000);

bool Probe(void* state, std::uint64_t address, std::size_t size, bool writable) {
    return static_cast<GuestMemory*>(state)->CanAccess(address, size,
                                                       writable ? GuestAccess::kWrite : GuestAccess::kRead);
}

bool Read(void* state, std::uint64_t address, void* output, std::size_t size) {
    return static_cast<GuestMemory*>(state)->Read(address, {static_cast<std::byte*>(output), size});
}

bool Write(void* state, std::uint64_t address, const void* data, std::size_t size) {
    return static_cast<GuestMemory*>(state)->Write(address, {static_cast<const std::byte*>(data), size});
}

BiwaGuestThunk Slot(BiwaNsoContext& context, std::uint64_t address) {
    if (address < context.thunk_base || (address - context.thunk_base) % 4 != 0) {
        return nullptr;
    }
    const auto index = (address - context.thunk_base) / 4;
    return index < context.thunk_count ? context.thunks[index] : nullptr;
}

std::uint64_t Resolve(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, std::string_view name) {
    if (!Write(&memory, kMemory + 1, name.data(), name.size()) ||
        !Write(&memory, kMemory + 1 + name.size(), "", 1)) {
        return 0;
    }
    BiwaCpu cpu{};
    cpu.x[1] = kMemory + 1;
    if (lookup(&cpu, &context) != BIWA_NSO_OK) {
        return 0;
    }
    return cpu.x[0];
}

BiwaGuestThunk Find(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, std::string_view name) {
    return Slot(context, Resolve(memory, context, lookup, name));
}

bool TestNvMap(GuestMemory& memory, BiwaNsoContext context) {
    using Call = NvnFrame::DriverCall;
    NvnFrame frame(biwa::graphics::FrameMode::kOffscreen);
    context.port_data = &frame;
    BiwaCpu cpu{};
    constexpr auto arg = kMemory + 128;
    constexpr char path[] = "/dev/nvmap";
    cpu.x[0] = kMemory;
    if (!Write(&memory, kMemory, path, sizeof(path)) ||
        NvnFrame::Driver(&cpu, &context, Call::kOpen) != BIWA_NSO_OK || !cpu.x[0]) return false;
    const auto descriptor = cpu.x[0];
    std::array<std::uint32_t, 12> words{4097};
    const auto issue = [&](unsigned request, BiwaNsoResult expected = BIWA_NSO_OK) {
        cpu.x[0] = descriptor;
        cpu.x[1] = request;
        cpu.x[2] = arg;
        return Write(&memory, arg, words.data(), sizeof(words)) &&
               NvnFrame::Driver(&cpu, &context, Call::kIoctl) == expected &&
               (expected != BIWA_NSO_OK || cpu.x[0] == 0) && Read(&memory, arg, words.data(), sizeof(words));
    };
    if (!issue(0xc0080101) || !words[1]) return false;
    const auto handle = words[1];
    words = {};
    cpu.x[0] = descriptor;
    cpu.x[1] = 0xc0180105;
    cpu.x[2] = arg;
    if (!Write(&memory, arg, words.data(), sizeof(words)) ||
        NvnFrame::Driver(&cpu, &context, Call::kIoctl) != BIWA_NSO_OK || cpu.x[0] != 4 ||
        !issue(0xc0080103, BIWA_NSO_HOST_CALLBACK_FAILED)) return false;
    words = {handle, 0, 1, 4096, 0, 0, kReadOnly, 0};
    if (!issue(0xc0200104, BIWA_NSO_MEMORY_FAULT) || context.fault_address != kReadOnly) return false;
    words[6] = static_cast<std::uint32_t>(kResourceStorage);
    words[7] = kResourceStorage >> 32;
    if (!issue(0xc0200104) || !issue(0xc0200104, BIWA_NSO_HOST_CALLBACK_FAILED)) return false;
    words = {0, handle};
    if (!issue(0xc008010e) || !words[0]) return false;
    words = {handle, 1};
    if (!issue(0xc00c0109) || words[2] != 8192) return false;
    words = {handle, 0xff};
    if (!issue(0xc00c0109, BIWA_NSO_HOST_CALLBACK_FAILED)) return false;
    words = {handle};
    if (!issue(0xc0080103) || words[1] != handle) return false;
    words = {handle};
    if (!issue(0xc0180105) || words[2] || words[3] || words[4] != 8192 || words[5] != 1) return false;
    constexpr char decoder_path[] = "/dev/nvhost-nvdec";
    cpu.x[0] = kMemory;
    if (!Write(&memory, kMemory, decoder_path, sizeof(decoder_path)) ||
        NvnFrame::Driver(&cpu, &context, Call::kOpen) != BIWA_NSO_OK) return false;
    const auto channel = cpu.x[0];
    const auto media = [&](unsigned request, BiwaNsoResult expected = BIWA_NSO_OK) {
        cpu.x[0] = channel;
        cpu.x[1] = request;
        cpu.x[2] = arg;
        cpu.x[3] = request == 0x40044801 ? 4 : 8;
        return Write(&memory, arg, words.data(), sizeof(words)) &&
               NvnFrame::Driver(&cpu, &context, Call::kIoctl) == expected &&
               Read(&memory, arg, words.data(), sizeof(words));
    };
    words = {static_cast<std::uint32_t>(descriptor)};
    if (!media(0x40044801)) return false;
    constexpr auto failed = BIWA_NSO_HOST_CALLBACK_FAILED;
    words = {2, 0, 0, handle, 0, 0xffffffff, 0};
    if (!media(0xc01c0009, failed) || words[4] || !media(0xc0140009, failed)) return false;
    words = {1, 0, 0, handle};
    if (!media(0xc014000a, failed) || !media(0xc0140009) || !words[4] || words[4] % 4096) return false;
    const auto dma = words[4];
    const std::array<std::uint32_t, 3> commands{0xf0u << 6, 0x20110001u, (dma + 256) >> 8};
    if (!Write(&memory, kResourceStorage, commands.data(), sizeof(commands))) return false;
    words = {1, 1, 0, 0, handle, 0, 3, handle, 8, handle, 256, 8};
    if (!media(0xc0300001, failed) || !frame.failure()->message().contains("relocations=1")) return false;
    words[10] = 512;
    if (!media(0xc0300001, failed) || !frame.failure()->message().contains("does not match")) return false;
    words[10] = 8192;
    if (!media(0xc0300001, failed) || !frame.failure()->message().contains("invalid nvhost relocation")) return false;
    words[10] = 256;
    words[11] = 32;
    if (!media(0xc0300001, failed) || !frame.failure()->message().contains("invalid nvhost relocation")) return false;
    words[11] = 8;
    words[8] = UINT32_MAX - 3;
    if (!media(0xc0300001, failed) || !frame.failure()->message().contains("invalid nvhost relocation")) return false;
    // Use distinct offsets in one backing object. Input must end exactly
    // at the allocation boundary. A later method must not alter the snapshot.
    const std::array<std::uint32_t, 15> vp9{
        0xf0u << 6, 0x10100002u, 0x80, 9, 0x10100002u, 0x101, (dma + 256) >> 8,
        0x10100002u, 0x102, (dma + 4096) >> 8, 0x10100002u, 0xc0, 1, 0x40100102u, 0x40110000u};
    const std::array<std::uint16_t, 4> dimensions{1280, 720, 1280, 1280};
    std::uint32_t length = 4096;
    const std::uint8_t flags = 1;
    words = {1, 0, 0, 0, handle, 0, static_cast<std::uint32_t>(vp9.size())};
    if (!Write(&memory, kResourceStorage, vp9.data(), sizeof(vp9)) ||
        !Write(&memory, kResourceStorage + 256 + 0x30, &length, sizeof(length)) ||
        !Write(&memory, kResourceStorage + 256 + 0x60, dimensions.data(), sizeof(dimensions)) ||
        !Write(&memory, kResourceStorage + 256 + 0x68, &flags, sizeof(flags)) ||
        !media(0xc01c0001, failed) ||
        !frame.failure()->message().contains("vp9=1280x720 strides=1280/1280 key_frame=true input_bytes=4096 vp9_keyframe_prefix=false")) return false;
    // Select the input first, then send an explicitly unmapped probability table.
    const std::array<std::uint32_t, 3> bad_table{0x10100002u, 0x5c0 / 4, UINT32_MAX};
    words[6] += 3;
    std::array<std::uint32_t, 18> extended{};
    std::copy_n(vp9.begin(), 10, extended.begin());
    std::copy(bad_table.begin(), bad_table.end(), extended.begin() + 10);
    std::copy(vp9.begin() + 10, vp9.end(), extended.begin() + 13);
    if (!Write(&memory, kResourceStorage, extended.data(), sizeof(extended)) ||
        !media(0xc01c0001, failed) || !frame.failure()->message().contains("unmapped NVDEC VP9 probability table"))
        return false;
    words[6] -= 3;
    if (!Write(&memory, kResourceStorage, vp9.data(), sizeof(vp9))) return false;
    const std::uint16_t zero_width = 0;
    if (!Write(&memory, kResourceStorage + 256 + 0x60, &zero_width, sizeof(zero_width)) ||
        !media(0xc01c0001, failed) || !frame.failure()->message().contains("invalid NVDEC VP9 dimensions") ||
        !Write(&memory, kResourceStorage + 256 + 0x60, dimensions.data(), sizeof(dimensions))) return false;
    ++length;
    if (!Write(&memory, kResourceStorage + 256 + 0x30, &length, sizeof(length)) ||
        !media(0xc01c0001, failed) || !frame.failure()->message().contains("invalid NVDEC VP9 input range")) return false;
    words = {UINT32_MAX, 0, 0, 0, handle, 0, 1};
    if (!media(0xc01c0001, failed) || !frame.failure()->message().contains("submit counts")) return false;
    words = {1, 0, 0, 0, handle, 8192, 1};
    if (!media(0xc01c0001, failed) || !frame.failure()->message().contains("command buffer 0")) return false;
    words[5] = 8188;
    const auto original = words;
    if (!media(0xc01c0001, failed) || words != original ||
        !frame.failure()->message().contains("/dev/nvhost-nvdec submit 0xc01c0001: buffers=1 words=1")) return false;
    words = {1, 0, 0, handle};
    if (!media(0xc0140009) || words[4] != dma || !media(0xc014000a)) return false;
    words = {handle};
    if (!issue(0xc0180105, failed)) return false;
    words = {1, 0, 0, handle};
    if (!media(0xc014000a) || !media(0xc014000a, failed)) return false;
    cpu.x[0] = channel;
    if (NvnFrame::Driver(&cpu, &context, Call::kClose) != BIWA_NSO_OK) return false;
    words = {handle};
    if (!issue(0xc0180105) || words[4] != 8192 || words[5] ||
        ((std::uint64_t{words[3]} << 32) | words[2]) != kResourceStorage ||
        !issue(0xc0180105, BIWA_NSO_HOST_CALLBACK_FAILED) ||
        !issue(0xffffffff, BIWA_NSO_HOST_CALLBACK_FAILED)) return false;
    cpu.x[0] = descriptor;
    if (NvnFrame::Driver(&cpu, &context, Call::kClose) != BIWA_NSO_OK ||
        !issue(0xc0080101, BIWA_NSO_HOST_CALLBACK_FAILED)) return false;
    constexpr char other[] = "/dev/unsupported";
    cpu.x[0] = kMemory;
    return Write(&memory, kMemory, other, sizeof(other)) &&
           NvnFrame::Driver(&cpu, &context, Call::kOpen) == BIWA_NSO_HOST_CALLBACK_FAILED &&
           frame.failure() && frame.failure()->message().contains(other);
}

bool TestNvdecPlane() {
    using namespace biwa::graphics;
    static_assert(NvdecPlaneBytes(1920, 1080) == 1920 * 1088);
    static_assert(NvdecPlaneBytes(1920, 540) == 1920 * 544);
    std::array<std::uint8_t, 4096> output;
    output.fill(0xee);
    std::array<std::uint8_t, 70 * 18> input;
    for (unsigned y = 0; y < 18; ++y)
        for (unsigned x = 0; x < 70; ++x) input[y * 70 + x] = y * 8 + x;
    if (TileNvdecPlane(output, 64, input, 70, 18) || TileNvdecPlane(output, 70, input, 70, 18) ||
        TileNvdecPlane(std::span(output).first(4095), 128, input, 70, 18) ||
        TileNvdecPlane(output, 128, input, 70, 17) || !TileNvdecPlane(output, 128, input, 70, 18)) return false;
    return output[0] == 0 && output[16] == 8 && output[32] == 16 && output[64] == 16 &&
           output[256] == 32 && output[512] == 64 && output[1024] == 64 && output[1030] == 0xee &&
           output[2048] == 128 && output[3072 + 16 + 5] == 205 && output[3072 + 16 + 6] == 0xee &&
           output[3072 + 64] == 0xee && output.back() == 0xee;
}

bool TestVp9Submit(BiwaNsoContext context, biwa::graphics::vp9::Picture params,
                   const biwa::graphics::vp9::Probabilities& table, std::span<const std::uint8_t> tile,
                   std::span<const std::uint8_t> key) {
    using Call = NvnFrame::DriverCall;
    NvnFrame frame(biwa::graphics::FrameMode::kOffscreen);
    GuestMemory memory;
    if (!memory.Map(kMemory, 0x1000, GuestAccess::kRead | GuestAccess::kWrite) ||
        !memory.Map(kResourceStorage, 0x8000, GuestAccess::kRead | GuestAccess::kWrite)) return false;
    context.state = &memory;
    context.port_data = &frame;
    BiwaCpu cpu{};
    const auto open = [&](const char* path) -> std::uint32_t {
        cpu.x[0] = kMemory;
        if (!Write(&memory, kMemory, path, std::strlen(path) + 1) ||
            NvnFrame::Driver(&cpu, &context, Call::kOpen) != BIWA_NSO_OK) return 0;
        return static_cast<std::uint32_t>(cpu.x[0]);
    };
    const auto map = open("/dev/nvmap"), ctrl = open("/dev/nvhost-ctrl"), channel = open("/dev/nvhost-nvdec");
    std::array<std::uint32_t, 18> args{};
    const auto ioctl = [&](unsigned fd, unsigned request, unsigned size, BiwaNsoResult expected = BIWA_NSO_OK) {
        cpu.x[0] = fd;
        cpu.x[1] = request;
        cpu.x[2] = kMemory;
        cpu.x[3] = size;
        return Write(&memory, kMemory, args.data(), sizeof(args)) &&
               NvnFrame::Driver(&cpu, &context, Call::kIoctl) == expected &&
               (expected != BIWA_NSO_OK || !cpu.x[0]) && Read(&memory, kMemory, args.data(), sizeof(args));
    };
    args = {0x8000};
    if (!map || !ctrl || !channel || !ioctl(map, 0xc0080101, 8)) return false;
    const auto handle = args[1];
    args = {handle, 0, 1, 4096, 0, 0, static_cast<unsigned>(kResourceStorage), kResourceStorage >> 32};
    if (!ioctl(map, 0xc0200104, 32)) return false;
    args = {map};
    if (!ioctl(channel, 0x40044801, 4)) return false;
    args = {};
    if (!ioctl(channel, 0xc0080002, 8) || !args[1]) return false;
    const auto sync = args[1];
    args = {1, 0, 0, handle};
    if (!ioctl(channel, 0xc0140009, 8)) return false;
    const auto base = args[4] >> 8;
    params[0x30] = static_cast<std::uint8_t>(tile.size());
    params[0x64] = params[0x66] = 64;
    std::array<std::uint8_t, 0x8000> bytes;
    bytes.fill(0xa5);
    std::copy(params.begin(), params.end(), bytes.begin() + 0x100);
    std::copy(table.begin(), table.end(), bytes.begin() + 0x200);
    std::copy(tile.begin(), tile.end(), bytes.begin() + 0x1100);
    if (!Write(&memory, kResourceStorage, bytes.data(), bytes.size())) return false;
    bool split = true;
    unsigned stream_size = 0;
    std::optional<unsigned> dependency;
    const auto submit = [&](unsigned uv, unsigned increment, BiwaNsoResult expected) {
        std::vector<std::uint32_t> stream{0xf0 << 6};
        const auto method = [&](unsigned offset, unsigned value) {
            stream.insert(stream.end(), {0x10100002, offset / 4, value});
        };
        method(0x200, 9);
        method(0x400, 0x2059);
        method(0x404, base + 1);
        method(0x408, base + 0x11);
        if (split) method(0x5c0, base + 2);
        method(0x5c4, base + 0x40);
        for (unsigned i = 0; i < 3; ++i) {
            method(0x430 + 4 * i, base + 0x20);
            method(0x474 + 4 * i, base + 0x30);
        }
        method(0x424, base + 0x12);
        method(0x43c, base + 0x20);
        method(0x480, base + uv);
        if (dependency)
            stream.insert(stream.end(), {0x40, 0x304e0005, *dependency, sync, 0xf0 << 6});
        method(0x300, 0x100);
        stream.push_back(0x40000100u | increment);
        stream_size = static_cast<unsigned>(stream.size());
        args = {1, 0, 1, 1, handle, 0, static_cast<unsigned>(stream.size()), sync, 1, UINT32_MAX, 0, 0, 0xa5a5a5a5};
        return Write(&memory, kResourceStorage, stream.data(), stream.size() * 4) &&
               ioctl(channel, 0xc0340001, 8, expected);
    };
    const auto threshold = [&](unsigned value) {
        args = {sync};
        return ioctl(ctrl, 0xc0080014, 8) && args[1] == value;
    };
    constexpr auto failed = BIWA_NSO_HOST_CALLBACK_FAILED;
    if (!submit(0x79, sync, failed) || args[12] != 0xa5a5a5a5 ||  // chroma crosses allocation end
        !submit(0x2f, sync, failed) || args[12] != 0xa5a5a5a5 ||  // overlaps luma
        !submit(0x30, sync + 1, failed) || args[12] != 0xa5a5a5a5 || !threshold(0)) return false;
    if (!Read(&memory, kResourceStorage, bytes.data(), bytes.size()) ||
        !std::all_of(bytes.begin() + 0x1200, bytes.end(), [](auto byte) { return byte == 0xa5; })) return false;
    if (!submit(0x30, sync, BIWA_NSO_OK) || args[12] != 1 || !threshold(1) ||
        !Read(&memory, kResourceStorage, bytes.data(), bytes.size())) return false;
    if (bytes[0x1200] != 16 || bytes[0x120c] || bytes[0x1210] != 64 || bytes[0x1238] != 0xa5) return false;
    for (unsigned i = 0x2000; i < 0x4000; ++i) {
        const auto expected = i < 0x3000 ? 81 : i < 0x3800 ? (i % 2 ? 240 : 90) : 0xa5;
        if (bytes[i] != expected) return false;
    }
    const auto wait = [&](unsigned id, unsigned value, unsigned timeout, BiwaNsoResult expected, unsigned result = 0) {
        const std::array fence{id, value};
        cpu.x[0] = 0;
        cpu.x[1] = kMemory;
        cpu.x[2] = timeout;
        return Write(&memory, kMemory, fence.data(), sizeof(fence)) &&
               NvnFrame::Driver(&cpu, &context, Call::kFenceWait) == expected &&
               (expected != BIWA_NSO_OK || cpu.x[0] == result);
    };
    const bool ok = wait(sync, 1, UINT32_MAX, BIWA_NSO_OK) && wait(sync, 2, 0, BIWA_NSO_OK, 5) &&
           wait(sync, 2, 10, failed) && wait(0, 0, 0, failed) && wait(sync + 1, 1, 0, failed) &&
           wait(sync, UINT32_MAX, 0, BIWA_NSO_OK) && threshold(1) &&
           submit(0x30, sync, BIWA_NSO_OK) && args[12] == 2 && threshold(2) &&
           wait(sync, 2, 10, BIWA_NSO_OK);
    if (!ok) return false;
    using namespace biwa::graphics::vp9;
    std::array<std::uint32_t, 3316> counts{};
    if (!Read(&memory, kResourceStorage + 0x4000, counts.data(), sizeof(counts)) ||
        (counts[324] + counts[325] == 0) || bytes[0x4000 + sizeof(counts)] != 0xa5) return false;

    // Synthetic lossless 64x64 sequence. Reuse the reference as the output
    // and check guest counts, pixels and fence on each successful submit.
    const auto next = [&](std::span<const std::uint8_t> payload, unsigned number, unsigned luma) {
        params[0x30] = static_cast<std::uint8_t>(payload.size());
        return Write(&memory, kResourceStorage + 0x100, params.data(), params.size()) &&
               Write(&memory, kResourceStorage + 0x1100, payload.data(), payload.size()) &&
               submit(0x30, sync, BIWA_NSO_OK) && args[12] == number && threshold(number) &&
               wait(sync, number, 0, BIWA_NSO_OK) && wait(sync, number + 1, 0, BIWA_NSO_OK, 5) &&
               Read(&memory, kResourceStorage, bytes.data(), bytes.size()) &&
               std::all_of(bytes.begin() + 0x2000, bytes.begin() + 0x3000,
                           [luma](auto v) { return v == luma; }) &&
               Read(&memory, kResourceStorage + 0x4000, counts.data(), sizeof(counts));
    };
    constexpr std::array<std::uint8_t, 14> repeat{
        0x86, 0, 0x40, 0x92, 0x9c, 0, 0x40, 0, 0, 2, 0, 0, 0x54, 0x70};
    auto probs = table;
    // Default probabilities used by the single 64x64 skip block.
    probs[1248 + 12 * 4] = 222;
    probs[1052] = 9;
    probs[1412] = 142;
    probs[1024 + 2 * 4] = 7;
    probs[1024 + 2 * 4 + 1] = 166;
    for (unsigned i = 0; i < 3; ++i)
        std::copy_n(params.data() + 0x60, 8, params.data() + 0x48 + i * 8);
    params[0x68] = 0x12;
    params[0x78] = params[0x79] = 1;
    if (!Write(&memory, kResourceStorage + 0x200, probs.data(), probs.size()) ||
        !next(std::span(repeat).last(2), 3, 81) || counts[325] != 1 || counts[258 + 1] != 1) return false;

    // Hide the Y=82 frame and refresh only AltRef (slot 2), using context
    // one. Showing Last must still give 81. A new key replaces all slots.
    constexpr std::array<std::uint8_t, 51> hidden{
        0x84, 0, 0x80, 0x49, 0x4e, 0x80, 0x20, 0, 0, 1, 0, 0, 0, 1, 0x33, 0xff, 0xff,
        0xf8, 0xeb, 0x30, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0d, 0x9f, 0xff, 0xff,
        0xfb, 0x3f, 0x20, 0, 2, 0x3f, 0xff, 0xff, 0xff, 0xdb, 0x23, 0, 0, 0, 0};
    constexpr std::array<std::uint8_t, 1> last{0x88}, alt{0x8a};
    split = false;
    params[0x68] = 1;
    if (!next(key, 4, 81)) return false;
    params[0x68] = 0x12;
    if (!next(repeat, 5, 81) || !next(hidden, 6, 82) || !next(last, 7, 81) || !next(alt, 8, 82)) return false;
    params[0x68] = 1;
    if (!next(key, 9, 81) || !next(alt, 10, 81)) return false;
    // A wait must be satisfied before decode. The submission cannot use
    // its own future increment to satisfy a pending dependency.
    dependency = 11;
    if (!submit(0x30, sync, failed) || args[12] != 0xa5a5a5a5 || !threshold(10)) return false;
    dependency = 10;
    if (!next(alt, 11, 81)) return false;

    // Drop the persistent mapping. The submit now carries the setup
    // relocation itself. The placeholder must survive both failure and
    // success, and a temporary pin must not leak into MAP_BUFFER state.
    args = {1, 0, 0, handle};
    if (!ioctl(channel, 0xc014000a, 8)) return false;
    constexpr unsigned setup_patch = 9 * 4;
    constexpr std::uint32_t placeholder = UINT32_MAX;
    const auto relocate = [&](unsigned patch, BiwaNsoResult expected) {
        args = {1, 1, 1, 1, handle, 0, stream_size, handle, patch, handle, 0x100, 8,
                sync, 1, UINT32_MAX, 0, 0, 0xa5a5a5a5};
        std::uint32_t value = 0;
        return Write(&memory, kResourceStorage + setup_patch, &placeholder, sizeof(placeholder)) &&
               ioctl(channel, 0xc0480001, 8, expected) &&
               Read(&memory, kResourceStorage + setup_patch, &value, sizeof(value)) && value == placeholder;
    };
    if (!relocate(0x800, failed) || args[17] != 0xa5a5a5a5 || !threshold(11) ||
        !relocate(setup_patch, BIWA_NSO_OK) || args[17] != 12 || !threshold(12)) return false;
    args = {1, 0, 0, handle};
    if (!ioctl(channel, 0xc014000a, 8, failed)) return false;
    const auto flush = [&](unsigned id, BiwaNsoResult expected) {
        const std::array packet{0x20000001u, 0x100u | id};
        args = {1, 0, 1, 1, handle, 0, 2, sync, 1, UINT32_MAX, 0, 0, 0xa5a5a5a5};
        return Write(&memory, kResourceStorage, packet.data(), sizeof(packet)) &&
               ioctl(channel, 0xc0340001, 8, expected);
    };
    if (!flush(sync + 1, failed) || args[12] != 0xa5a5a5a5 || !threshold(12) ||
        !flush(sync, BIWA_NSO_OK) || args[12] != 13 || !wait(sync, 13, 0, BIWA_NSO_OK)) return false;
    const auto channel_wait = [&](unsigned value, unsigned timeout, BiwaNsoResult result, unsigned status) {
        cpu.x[0] = 1;
        cpu.x[1] = sync;
        cpu.x[2] = value;
        cpu.x[3] = 0;
        cpu.x[4] = timeout;
        return NvnFrame::Driver(&cpu, &context, Call::kChannelWait) == result &&
               (result != BIWA_NSO_OK || cpu.x[0] == status);
    };
    if (!channel_wait(13, UINT32_MAX, BIWA_NSO_OK, 0) || !channel_wait(14, 0, BIWA_NSO_OK, 5) ||
        !channel_wait(14, 10, failed, 0)) return false;
    cpu.x[0] = channel;
    if (NvnFrame::Driver(&cpu, &context, Call::kClose) != BIWA_NSO_OK ||
        !wait(sync, 13, 0, failed) || !channel_wait(13, 0, failed, 0)) return false;

    Session isolated;
    if (isolated.DecodePacket(alt, 64, 64) || !isolated.DecodePacket(key, 64, 64) ||
        !isolated.DecodePacket(repeat, 64, 64)) return false;
    const auto invisible = isolated.DecodePacket(hidden, 64, 64);
    const auto visible = isolated.DecodePacket(alt, 64, 64);
    if (!invisible || invisible->display || !visible || !visible->display ||
        invisible->pixels != visible->pixels || Session{}.DecodePacket(alt, 64, 64)) return false;

    // Intra-only 64x64 red. Refresh only AltRef, with reset=2 on
    // context 2 and then reset=3 on context 3. The tile is unchanged.
    std::vector<std::uint8_t> intra{
        0x84, 0xc9, 0x30, 0x68, 0x40, 0x80, 7, 0xe0, 7, 0xe6, 0, 0x70,
        0x48, 0x38, 0x30, 0, 0, 0, 0x40, 0, 0};
    intra.insert(intra.end(), tile.begin(), tile.end());
    for (unsigned reset : {2u, 3u}) {
        if (reset == 3) {
            intra[1] = 0xe9;
            intra[9] = 0xe7;
        }
        const auto red = isolated.DecodePacket(intra, 64, 64);
        const auto refreshed = isolated.DecodePacket(alt, 64, 64);
        if (!red || red->display || !refreshed || red->pixels != refreshed->pixels ||
            refreshed->pixels.front() != 81) return false;
    }
    // A smaller lossless blue keyframe must replace every old reference.
    constexpr std::array<std::uint8_t, 44> blue{
        0x82, 0x49, 0x83, 0x42, 0, 1, 0xf0, 1, 0xf6, 0, 0x38, 0x24, 0x1c, 0x18, 0, 0,
        0, 0x20, 0, 0, 0x5f, 0x3f, 0xff, 0xff, 0xf3, 0x9c, 0xa0, 0x0c, 0x7f, 0xff, 0xff,
        0xfe, 0xd9, 0x18, 0x0e, 0x1f, 0xff, 0xff, 0xf1, 0x8a, 0x86, 0x66, 0x90, 0};
    const auto resized = isolated.DecodePacket(blue, 32, 32);
    const auto shown = isolated.DecodePacket(alt, 32, 32);
    if (!resized || !shown || resized->pixels != shown->pixels || shown->pixels.size() != 1536 ||
        shown->pixels.front() != 41) return false;

    // A guest key reset and an allocation release independently invalidate
    // stale surface identities, even if the underlying address is reused.
    Session split_session;
    const Surface a{0x1000, 0x2000, 64, 64}, b{0x3000, 0x4000, 64, 64};
    params[0x68] = 1;
    if (!split_session.DecodeTiles(params, table, tile, a, {}) ||
        !split_session.DecodeTiles(params, table, tile, b, {})) return false;
    params[0x68] = 8; // error-resilient inter, previous motion vectors disabled
    const auto skip = std::span(repeat).last(2);
    if (split_session.DecodeTiles(params, probs, skip, a, {a, a, a}) ||
        !split_session.DecodeTiles(params, probs, skip, a, {b, b, b})) return false;
    split_session.Unmap(0x3000, 0x2000);
    return !split_session.DecodeTiles(params, probs, skip, a, {b, b, b});
}

bool TestVp9Keyframe(BiwaNsoContext context) {
    using namespace biwa::graphics::vp9;
    Picture p{};
    p[0x60] = p[0x62] = 64;
    p[0x68] = p[0x76] = p[0xe4] = p[0xe5] = 1;
    p[0xe7] = p[0xe8] = 255;
    Probabilities table{};
    std::copy(kSkipDefaults.begin(), kSkipDefaults.end(), table.begin() + 1335);
    // Fill even unused rows with a sentinel to catch accidental padding reads.
    std::fill(table.begin() + 1440, table.end(), 0xab);
    unsigned cursor = 0;
    for (unsigned group = 0; group < 16; ++group) {
        for (unsigned band = 0; band < 6; ++band) {
            for (unsigned row = 0; row < (band ? 6u : 3u); ++row) {
                const auto offset = 1440 + ((group * 6 + band) * 6 + row) * 4;
                std::copy_n(kCoefficientDefaults.begin() + cursor, 3, table.begin() + offset);
                cursor += 3;
            }
        }
    }
    // Independent reference headers from libvpx-vp9 encoding synthetic
    // frames (64x64 red lossless and 1280x720 black CRF 26).
    constexpr std::array<std::uint8_t, 20> lossless{
        0x82, 0x49, 0x83, 0x42, 0, 3, 0xf0, 3, 0xf6, 0, 0x38, 0x24, 0x1c, 0x18, 0, 0, 0, 0x20, 0, 0};
    constexpr std::array<std::uint8_t, 26> tile{
        0x78, 0xb9, 0xff, 0xff, 0xfc, 0x8d, 0x78, 0x03, 0x1f, 0xff, 0xff, 0xfe, 0xcf,
        0xc8, 0x70, 0xff, 0xff, 0xff, 0xf6, 0xc8, 0xc0, 0x33, 0x35, 0x88, 0x48, 0x00};
    const auto first = AssembleKeyframe(p, table, tile);
    if (!first || first->uncompressed_size != 18 || first->compressed_size != 2 ||
        first->packet.size() != lossless.size() + tile.size() || !std::equal(lossless.begin(), lossless.end(), first->packet.begin()) ||
        !std::equal(tile.begin(), tile.end(), first->packet.begin() + lossless.size())) return false;
    if (!TestVp9Submit(context, p, table, tile, first->packet)) {
        std::cerr << "NVDEC VP9 guest output or completion mismatch\n";
        return false;
    }
    const auto red = DecodeKeyframe(first->packet, 64, 64);
    if (!red || red->size() != 6144 || DecodeKeyframe(first->packet, 32, 64) ||
        DecodeKeyframe(std::span(first->packet).first(4), 64, 64)) return false;
    for (unsigned i = 0; i < red->size(); ++i) {
        if ((*red)[i] != (i < 4096 ? 81 : i % 2 ? 240 : 90)) return false;
    }

    p[0x60] = 0;
    p[0x61] = 5;
    p[0x62] = 0xd0;
    p[0x63] = 2;
    p[0x72] = 23;
    p[0x76] = 0;
    p[0x77] = 3;
    p[0x7e] = 2;
    table[1440 + 3 * 576 + 2] = 1;
    table[1440 + 3 * 576 + 44] = 255;
    table[1336] = 7;
    table[1337] = 1;
    constexpr std::array<std::uint8_t, 28> lossy{
        0x82, 0x49, 0x83, 0x42, 0, 0x4f, 0xf0, 0x2c, 0xf6, 0, 0x38, 0x24, 0x1c, 0x18,
        0x2e, 0x18, 0, 0x28, 0x61, 0xf6, 0x3a, 0xfa, 0x40, 0x2e, 0x68, 0xff, 0x4a, 0x80};
    std::array<std::uint8_t, 16> tiles{0,0,0,1,2, 0,0,0,1,3, 0,0,0,1,4, 5};
    const auto second = AssembleKeyframe(p, table, tiles);
    if (!second || second->uncompressed_size != 18 || second->compressed_size != 10 ||
        second->packet.size() != lossy.size() + tiles.size() ||
        !std::equal(lossy.begin(), lossy.end(), second->packet.begin()) ||
        !std::equal(tiles.begin(), tiles.end(), second->packet.begin() + lossy.size())) return false;
    for (unsigned size = 0; size < tiles.size(); ++size) {
        if (AssembleKeyframe(p, table, std::span(tiles).first(size))) return false;
    }
    auto invalid = p;
    invalid[0x7e] = 255;
    if (AssembleKeyframe(invalid, table, tiles)) return false;
    invalid = p;
    invalid[0x80] = 1;
    if (AssembleKeyframe(invalid, table, tiles)) return false;
    table[1440] = 0;
    return !AssembleKeyframe(p, table, tiles);
}

bool TestHost1xInspection() {
    using biwa::graphics::HasVp9KeyframePrefix;
    constexpr std::array<std::uint8_t, 4> key{0x82, 0x49, 0x83, 0x42};
    constexpr std::array<std::uint8_t, 5> high{0xb1, 0x24, 0xc1, 0xa1, 0x00};
    static_assert(HasVp9KeyframePrefix(key) && HasVp9KeyframePrefix(high));
    static_assert(!HasVp9KeyframePrefix(std::span(key).first(3)) && !HasVp9KeyframePrefix(std::span(high).first(4)));
    for (const auto first : {0x02u, 0x86u, 0x8au, 0x8eu}) {
        auto invalid = key;
        invalid[0] = static_cast<std::uint8_t>(first);
        if (HasVp9KeyframePrefix(invalid)) return false;
    }
    biwa::graphics::Host1xInspection stream;
    // SETCLASS, split INCR, a masked execute, IMM and two NONINCR writes.
    constexpr std::array first{0xf0u << 6, 0x10100002u, 0x80u};
    constexpr std::array last{3u, 0x30100003u, 0xc0u, 1u, 0x40100080u, 0x20110002u, 5u, 9u};
    if (!stream.Feed(first).empty() || stream.Complete() || !stream.Feed(last).empty() ||
        !stream.Complete() || stream.CodecLabel() != "9 (VP9)" || stream.nvdec_methods != 4 || stream.executes != 1) return false;
    constexpr std::array other{0x5du << 6, 0x40100080u, 0x40110003u};
    if (!stream.Feed(other).empty() || stream.codec != 9) return false;
    constexpr std::array invalid{0x1fff0002u, 0u, 0u};
    constexpr std::array gather{0x60000001u};
    return !stream.Feed(invalid).empty() && !biwa::graphics::Host1xInspection{}.Feed(gather).empty();
}

bool TestMediaChannels(GuestMemory& memory, BiwaNsoContext context) {
    using Call = NvnFrame::DriverCall;
    NvnFrame frame(biwa::graphics::FrameMode::kOffscreen);
    context.port_data = &frame;
    BiwaCpu cpu{};
    const auto open = [&](const char* path) -> std::uint32_t {
        cpu.x[0] = kMemory;
        if (!Write(&memory, kMemory, path, std::strlen(path) + 1) ||
            NvnFrame::Driver(&cpu, &context, Call::kOpen) != BIWA_NSO_OK) return 0;
        return static_cast<std::uint32_t>(cpu.x[0]);
    };
    const auto close = [&](std::uint32_t fd) {
        cpu.x[0] = fd;
        return NvnFrame::Driver(&cpu, &context, Call::kClose) == BIWA_NSO_OK && cpu.x[0] == 0;
    };
    const auto bind = [&](std::uint32_t fd, std::uint32_t map, BiwaNsoResult expected) {
        cpu.x[0] = fd;
        cpu.x[1] = 0x40044801;
        cpu.x[2] = kMemory;
        cpu.x[3] = sizeof(map);
        return Write(&memory, kMemory, &map, sizeof(map)) &&
               NvnFrame::Driver(&cpu, &context, Call::kIoctl) == expected &&
               (expected != BIWA_NSO_OK || cpu.x[0] == 0);
    };
    const auto map = open("/dev/nvmap");
    const auto control = open("/dev/nvhost-ctrl");
    const auto decoder = open("/dev/nvhost-nvdec");
    const auto vic = open("/dev/nvhost-vic");
    constexpr auto failed = BIWA_NSO_HOST_CALLBACK_FAILED;
    if (!map || !control || !decoder || !vic || !bind(control, map, failed) ||
        !bind(decoder, control, failed) || !bind(vic, 0, failed)) return false;
    cpu.x[0] = decoder;
    cpu.x[3] = 3;
    if (NvnFrame::Driver(&cpu, &context, Call::kIoctl) != failed) return false;
    cpu.x[3] = 4;
    cpu.x[2] = 0;
    if (NvnFrame::Driver(&cpu, &context, Call::kIoctl) != BIWA_NSO_MEMORY_FAULT ||
        context.fault_address != 0 || !bind(decoder, map, BIWA_NSO_OK) || !bind(decoder, map, failed) ||
        !bind(vic, map, BIWA_NSO_OK)) return false;
    const auto query = [&](std::uint32_t fd, std::uint32_t request, std::uint32_t arg,
                           BiwaNsoResult expected = BIWA_NSO_OK) -> std::uint32_t {
        std::array<std::uint32_t, 2> words{arg, UINT32_MAX};
        cpu.x[0] = fd;
        cpu.x[1] = request;
        cpu.x[2] = kMemory;
        cpu.x[3] = (request >> 16) & 0x3fff;
        if (!Write(&memory, kMemory, words.data(), sizeof(words)) ||
            NvnFrame::Driver(&cpu, &context, Call::kIoctl) != expected ||
            !Read(&memory, kMemory, words.data(), sizeof(words)) || words[0] != arg) return UINT32_MAX;
        return expected == failed || cpu.x[3] == 4 ? 0 : words[1];
    };
    constexpr auto get = 0xc0080002u, read = 0xc0080014u, timeout = 0x40040007u;
    if (query(decoder, timeout, 1000) || query(control, timeout, 1000, failed) ||
        query(decoder, get, 1, failed) || query(control, read, 0, failed)) return false;
    const auto point = query(decoder, get, 0);
    const auto other = query(vic, get, 0);
    if (!point || point >= 192 || !other || other >= 192 || other == point ||
        query(decoder, get, 0) != point || query(control, read, point) || query(control, read, other)) return false;
    cpu.x[0] = decoder;
    cpu.x[1] = 0xc0080101;
    if (NvnFrame::Driver(&cpu, &context, Call::kIoctl) != failed || !frame.failure() ||
        !frame.failure()->message().contains("/dev/nvhost-nvdec request 0xc0080101") || !close(map)) return false;
    const auto replacement = open("/dev/nvmap");
    return replacement && replacement != map && bind(decoder, map, failed) &&
           bind(decoder, replacement, BIWA_NSO_OK) && close(decoder) && !close(decoder) &&
           bind(decoder, replacement, failed) && !query(control, read, point, failed) &&
           !query(control, read, other) && close(vic) && close(control) && close(replacement);
}

bool TestUnimplementedCalls(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, NvnFrame& nvn) {
    constexpr std::string_view first = "nvnUnimplementedOne";
    constexpr std::string_view second = "nvnUnimplementedTwo";
    const auto one = Resolve(memory, context, lookup, first);
    const auto two = Resolve(memory, context, lookup, second);
    if (!Slot(context, one) || !Slot(context, two) || one == two ||
        Resolve(memory, context, lookup, first) != one) {
        std::cerr << "Unknown NVN procedures must get distinct, stable guest addresses\n";
        return false;
    }

    static constexpr BiwaNsoBlock call{.run = [](BiwaCpu* cpu, BiwaNsoContext* ctx) {
        cpu->x[30] = ctx->base + 4;
        cpu->pc = cpu->x[0];
        return BIWA_NSO_OK;
    }};
    static constexpr BiwaNsoProgram program{.text_size = 8, .blocks = &call, .block_count = 1};
    context.base = 0x8000;
    for (const auto& [address, message] : std::array{
             std::pair{one, "[nvn] nvnUnimplementedOne is not implemented"},
             std::pair{two, "[nvn] nvnUnimplementedTwo is not implemented"}}) {
        BiwaCpu cpu{};
        cpu.x[0] = address;
        if (biwa_nso_execute(&program, &cpu, &context, 0x9000, 3) != BIWA_NSO_HOST_CALLBACK_FAILED ||
            cpu.pc != address || cpu.x[30] != context.base + 4 || !nvn.failure() ||
            nvn.failure()->code() != biwa::Errc::kUnsupported || nvn.failure()->message() != message) {
            std::cerr << "Calls to diagnostic thunks must report the procedure selected by the guest PC\n";
            return false;
        }
    }
    return true;
}

bool InitializeObjects(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, const NvnFrame& nvn) {
    BiwaCpu cpu{};
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> args) {
        const auto invoke = Find(memory, context, lookup, name);
        if (!invoke) {
            return BIWA_NSO_MISSING_BLOCK;
        }
        cpu = {};
        std::ranges::copy(args, cpu.x);
        return invoke(&cpu, &context);
    };

    constexpr std::uint64_t dev_builder = kMemory + 0x100;
    constexpr std::uint64_t queue_builder = kMemory + 0x140;
    constexpr std::uint64_t copied_builder = kMemory + 0x180;
    constexpr std::uint64_t pool_builder = kMemory + 0x1c0;
    constexpr std::uint64_t texture_builder = kMemory + 0x200;
    constexpr std::uint64_t window_builder = kMemory + 0x280;
    constexpr std::uint64_t target_pointer = kMemory + 0x2c0;
    constexpr std::uint64_t buffer_builder = kMemory + 0x300;
    constexpr std::uint64_t short_builder = kPoolStorage + kPoolSize - 56;
    constexpr auto label_address = kMemory + 0x390;
    constexpr char pool_label[] = "render targets";

    if (call("nvnDeviceBuilderSetDefaults", {short_builder}) != BIWA_NSO_MEMORY_FAULT ||
        context.fault_address != short_builder ||
        call("nvnDeviceBuilderSetDefaults", {kReadOnly}) != BIWA_NSO_MEMORY_FAULT ||
        context.fault_address != kReadOnly ||
        call("nvnDeviceBuilderSetDefaults", {dev_builder}) != BIWA_NSO_OK ||
        call("nvnDeviceInitialize", {kReadOnly, dev_builder}) != BIWA_NSO_MEMORY_FAULT ||
        context.fault_address != kReadOnly ||
        call("nvnDeviceInitialize", {kDevice, dev_builder}) != BIWA_NSO_OK || cpu.x[0] != 1) {
        std::cerr << "The device must validate the whole builder and writable object spans\n";
        return false;
    }

    std::array<std::byte, 0x40> queue_bytes{};
    std::uint32_t min_max_filtering = UINT32_MAX;
    const auto capability = kMemory + 0x380;
    if (!Write(&memory, capability, &min_max_filtering, sizeof(min_max_filtering)) ||
        call("nvnDeviceGetInteger", {kDevice, 0x28, capability}) != BIWA_NSO_OK ||
        !Read(&memory, capability, &min_max_filtering, sizeof(min_max_filtering)) || min_max_filtering != 0 ||
        call("nvnDeviceGetInteger", {kDevice, 0x28, kReadOnly}) != BIWA_NSO_MEMORY_FAULT) {
        std::cerr << "NVN capability queries must report unsupported features and validate the output pointer\n";
        return false;
    }
    constexpr std::pair<std::uint32_t, std::uint32_t> device_limits[] = {
        {0x00, 53}, {0x01, 312}, {0x03, 65536}, {0x04, 256}, {0x08, 16},
        {0x0f, 32}, {0x10, 32}, {0x11, 256}, {0x12, 256}, {0x4e, 1024},
    };
    for (const auto& [property, expected] : device_limits) {
        std::uint32_t value = 0;
        if (call("nvnDeviceGetInteger", {kDevice, property, capability}) != BIWA_NSO_OK ||
            !Read(&memory, capability, &value, sizeof(value)) || value != expected) {
            std::cerr << "Incorrect NVN device limit for property " << property << '\n';
            return false;
        }
    }
    if (call("nvnQueueBuilderSetDevice", {queue_builder, kDevice}) != BIWA_NSO_OK ||
        call("nvnQueueBuilderSetDefaults", {queue_builder}) != BIWA_NSO_OK ||
        call("nvnQueueBuilderSetCommandMemorySize", {queue_builder, 0x100000}) != BIWA_NSO_OK ||
        call("nvnQueueBuilderSetControlMemorySize", {queue_builder, 0x4000}) != BIWA_NSO_OK ||
        call("nvnQueueBuilderSetCommandFlushThreshold", {queue_builder, 0x100000}) != BIWA_NSO_OK ||
        !memory.Read(queue_builder, queue_bytes) || !memory.Write(copied_builder, queue_bytes) ||
        call("nvnQueueInitialize", {kDevice + 8, copied_builder}) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        call("nvnQueueInitialize", {kQueue, copied_builder}) != BIWA_NSO_OK || cpu.x[0] != 1) {
        std::cerr << "Queue builders should copy by value, preserve their device, and reject overlapping objects\n";
        return false;
    }

    if (call("nvnMemoryPoolBuilderSetDefaults", {pool_builder}) != BIWA_NSO_OK ||
        call("nvnMemoryPoolBuilderSetDevice", {pool_builder, kDevice}) != BIWA_NSO_OK ||
        call("nvnMemoryPoolBuilderSetFlags", {pool_builder, 0xa4}) != BIWA_NSO_OK ||
        call("nvnMemoryPoolBuilderSetStorage", {pool_builder, kReadOnly, kPoolSize}) != BIWA_NSO_OK ||
        call("nvnMemoryPoolInitialize", {kPool, pool_builder}) != BIWA_NSO_MEMORY_FAULT ||
        context.fault_address != kReadOnly ||
        call("nvnMemoryPoolBuilderSetStorage", {pool_builder, kPoolStorage, kPoolSize}) != BIWA_NSO_OK ||
        call("nvnMemoryPoolInitialize", {kPool, pool_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        !Write(&memory, label_address, pool_label, sizeof(pool_label)) ||
        call("nvnMemoryPoolSetDebugLabel", {kPool, label_address}) != BIWA_NSO_OK ||
        call("nvnMemoryPoolMap", {kPool}) != BIWA_NSO_OK || cpu.x[0] != kPoolStorage ||
        call("nvnMemoryPoolGetSize", {kPool}) != BIWA_NSO_OK || cpu.x[0] != kPoolSize) {
        std::cerr << "A cached pool must validate guest storage and return its guest address and size\n";
        return false;
    }

    constexpr auto texture_pool = kBuffer + 0x40;
    constexpr auto sampler_pool = texture_pool + 0x20;
    constexpr auto descriptors = 256;
    if (call("nvnTexturePoolInitialize", {texture_pool, kPool, 1, descriptors}) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        call("nvnTexturePoolInitialize", {texture_pool, kPool, 0x3000, descriptors}) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        call("nvnTexturePoolInitialize", {texture_pool, kPool, 0, descriptors}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnSamplerPoolInitialize", {sampler_pool, kPool, 0x2000, descriptors}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnMemoryPoolFinalize", {kPool}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnSamplerPoolFinalize", {sampler_pool}) != BIWA_NSO_OK ||
        call("nvnTexturePoolFinalize", {texture_pool}) != BIWA_NSO_OK) {
        std::cerr << "Descriptor pools must fit aligned backing storage and retain it until finalization\n";
        return false;
    }

    constexpr std::uint64_t packaged_address = label_address + 0x20;
    constexpr std::uint64_t packaged = 0x1000700000001;
    constexpr std::uint64_t different_layout = 0;
    if (!Write(&memory, packaged_address, &packaged, sizeof(packaged)) ||
        call("nvnTextureBuilderSetDefaults", {texture_builder}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDevice", {texture_builder, kDevice}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 64, 65}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 4}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, packaged_address}) != BIWA_NSO_OK ||
        !Write(&memory, packaged_address, &different_layout, sizeof(different_layout))) {
        std::cerr << "The builder must copy the packaged layout by value\n";
        return false;
    }
    for (const auto& [format, size] : std::array{std::pair{0x46u, 4096u}, std::pair{0x48u, 8192u}, std::pair{0x49u, 4096u},
                                                std::pair{0x4bu, 8192u}, std::pair{0x4cu, 8192u},
                                                std::pair{0x4eu, 8192u}, std::pair{0x79u, 8192u},
                                                std::pair{0x87u, 8192u}, std::pair{0x8au, 3072u},
                                                std::pair{0x8bu, 3072u}, std::pair{0x8du, 2048u},
                                                std::pair{0x8eu, 2048u}, std::pair{0x92u, 1024u},
                                                std::pair{0x94u, 1024u}}) {
        if (call("nvnTextureBuilderSetFormat", {texture_builder, format}) != BIWA_NSO_OK ||
            call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 512 ||
            call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != size ||
            call("nvnTextureBuilderSetStorage", {texture_builder, kPool, kPoolSize - size}) != BIWA_NSO_OK ||
            call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
            call("nvnTextureGetFormat", {kTexture}) != BIWA_NSO_OK || cpu.x[0] != format ||
            call("nvnTextureFinalize", {kTexture}) != BIWA_NSO_OK) {
            std::cerr << "Compressed textures must fit the packaged GOB height and block footprint\n";
            return false;
        }
    }
    if (call("nvnTextureBuilderSetFormat", {texture_builder, 0x4c}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 64, 64}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 7}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 7680 ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, kPoolSize - 7680}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 1}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x01}) != BIWA_NSO_OK ||
        call("nvnTextureGetFormat", {kTexture}) != BIWA_NSO_OK || cpu.x[0] != 0x4c ||
        call("nvnTextureGetLevels", {kTexture}) != BIWA_NSO_OK || cpu.x[0] != 7 ||
        call("nvnTextureGetSamples", {kTexture}) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        call("nvnTextureGetFlags", {kTexture}) != BIWA_NSO_OK || cpu.x[0] != 4 ||
        call("nvnTextureFinalize", {kTexture}) != BIWA_NSO_OK ||
        call("nvnTextureGetFormat", {kTexture}) != BIWA_NSO_HOST_CALLBACK_FAILED) {
        std::cerr << "Packaged 2D BC5 textures must accept a complete mip chain\n";
        return false;
    }
    if (call("nvnTextureBuilderSetFormat", {texture_builder, 0x01}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 4, 4}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 512 ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, kPoolSize - 512}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnTextureFinalize", {kTexture}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetWidth", {texture_builder, 65}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1024) {
        std::cerr << "Packaged R8 textures must use one byte per texel in the GOB pitch\n";
        return false;
    }
    // Rectangular blocks produce 20 columns by 43 rows, padded to eight GOBs in height.
    constexpr std::uint64_t rectangular_layout = 0x1000700000003;
    if (!Write(&memory, packaged_address, &rectangular_layout, sizeof(rectangular_layout)) ||
        call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, packaged_address}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x8d}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 160, 256}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 20 * 64 * 16) {
        std::cerr << "ASTC 8x6 must round each dimension independently\n";
        return false;
    }
    // 720 by 519 blocks, with the last block row padded to a 16-GOB boundary.
    constexpr std::uint64_t tall_layout = 0x1000700000004;
    if (!Write(&memory, packaged_address, &tall_layout, sizeof(tall_layout)) ||
        call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, packaged_address}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x92}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 7200, 5184}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 720 * 640 * 16) {
        std::cerr << "ASTC 10x10 must round partial blocks before applying GOB alignment\n";
        return false;
    }
    if (call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, 0}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 48, 33}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x25}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 12288) {
        std::cerr << "Clearing the packaged layout must restore automatic sizing\n";
        return false;
    }

    if (call("nvnTextureBuilderSetSize2D", {texture_builder, 64, 64}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetTarget", {texture_builder, 4}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDepth", {texture_builder, 6}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 7}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 0xc}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0x30000 ||
        call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0x10000 ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 4}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0x24000) {
        std::cerr << "Layered mip storage must align the mip chain for each layer before rounding the full size\n";
        return false;
    }

    constexpr std::uint64_t pictogram_layout = 0x1000700000004;
    if (!Write(&memory, packaged_address, &pictogram_layout, sizeof(pictogram_layout)) ||
        call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, packaged_address}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x4e}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 1024, 1024}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDepth", {texture_builder, 4}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 1}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0x400000 ||
        call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 512) {
        std::cerr << "The packaged BC7 sRGB pictogram array must occupy four 1 MiB layers\n";
        return false;
    }

    if (call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, 0}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x25}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetTarget", {texture_builder, 2}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 32, 16}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDepth", {texture_builder, 20}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 1}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 512 ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 65536) {
        std::cerr << "3D texture storage must round the depth to whole blocks\n";
        return false;
    }

    constexpr auto volume_data = kSecondStorage;
    constexpr auto volume_region = kSecondStorage + 0x1000;
    constexpr std::array<std::uint32_t, 6> volume_box{0, 0, 0, 18, 9, 3};
    std::array<std::uint32_t, 18 * 9 * 3> volume{};
    volume.front() = 0x44332211;
    volume.back() = 0x88776655;
    std::uint32_t first = 0, last = 0;
    // The last texel is in block row 1, column 1, slice 2 and byte 4 of its GOB.
    constexpr auto last_texel = 3 * 2048 + 2 * 512 + 4;
    if (!Write(&memory, volume_data, volume.data(), sizeof(volume)) ||
        !Write(&memory, volume_region, volume_box.data(), sizeof(volume_box)) ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 18, 9}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDepth", {texture_builder, 3}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, 0x1000}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnTextureWriteTexels", {kTexture, 0, volume_region, volume_data}) != BIWA_NSO_OK ||
        !Read(&memory, kPoolStorage + 0x1000, &first, sizeof(first)) || first != volume.front() ||
        !Read(&memory, kPoolStorage + 0x1000 + last_texel, &last, sizeof(last)) || last != volume.back() ||
        call("nvnTextureFinalize", {kTexture}) != BIWA_NSO_OK) {
        std::cerr << "3D texture writes must address Tegra blocks, GOB slices and texels in guest storage\n";
        return false;
    }

    // The decoder exports one borrowed NvMap pool handle. Verify size,
    // byte offset, block height, sRGB encoding and descriptor boundaries.
    std::array<std::uint32_t, 23> surface{};
    surface.back() = 0xabcdef12;
    if (!Write(&memory, volume_data, surface.data(), sizeof(surface)) ||
        call("nvnTextureBuilderSetDefaults", {texture_builder}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDevice", {texture_builder, kDevice}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x38}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 48, 32}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 6}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, 0x1000}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnTextureGetNvRmSurfaceNVX", {kTexture, 1, volume_data}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnTextureGetNvRmSurfaceNVX", {kTexture, 0, kReadOnly}) != BIWA_NSO_MEMORY_FAULT ||
        call("nvnTextureGetNvRmSurfaceNVX", {kTexture, 0, volume_data}) != BIWA_NSO_OK || !cpu.x[0] ||
        !Read(&memory, volume_data, surface.data(), sizeof(surface)) ||
        surface[0] != 48 || surface[1] != 32 || surface[2] != 0x532120 || surface[3] != 2 ||
        surface[4] != 3 || surface[5] != 192 || !surface[6] || surface[7] != 0x1000 ||
        surface[8] != 0xfe || surface[9] != 2 || surface[14] != 6144 || surface.back() != 0xabcdef12 ||
        call("nvnTextureFinalize", {kTexture}) != BIWA_NSO_OK) {
        std::cerr << "Video surface export mismatch\n";
        return false;
    }

    if (call("nvnTextureBuilderSetDefaults", {texture_builder}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDevice", {texture_builder, kDevice}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x38}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetSize2D", {texture_builder, 1920, 1080}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 0x06}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0x870000 ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 2}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 1}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 0xd}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0x10000 ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0x870000 ||
        call("nvnTextureBuilderSetFormat", {texture_builder, 0x25}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 0}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetWidth", {texture_builder, 48}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetHeight", {texture_builder, 32}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetDepth", {texture_builder, 1}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 2}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 512 ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 8192 ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, 0x1000}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnTextureFinalize", {kTexture}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetLevels", {texture_builder, 1}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 0x10}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 32 ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 6144 ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 0x40}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetStride", {texture_builder, 384}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderGetStorageAlignment", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 128 ||
        call("nvnTextureBuilderGetStorageSize", {texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 12288 ||
        call("nvnTextureBuilderSetStride", {texture_builder, 0}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetFlags", {texture_builder, 0}) != BIWA_NSO_OK ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, kPoolSize - 0x200}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, 0x1004}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        call("nvnTextureBuilderSetStorage", {texture_builder, kPool, 0x1000}) != BIWA_NSO_OK ||
        call("nvnTextureInitialize", {kTexture, texture_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnMemoryPoolFinalize", {kPool}) != BIWA_NSO_HOST_CALLBACK_FAILED) {
        std::cerr << "Texture creation must fit its pool and keep that pool live\n";
        return false;
    }

    constexpr auto triangle_bytes = sizeof(biwa::graphics::DrawTriangle);
    constexpr std::uint64_t vertex_offset = 0x3000;
    constexpr auto vertices = kPoolStorage + vertex_offset;
    if (call("nvnBufferBuilderSetDefaults", {buffer_builder}) != BIWA_NSO_OK ||
        call("nvnBufferBuilderSetDevice", {buffer_builder, kDevice}) != BIWA_NSO_OK ||
        call("nvnBufferBuilderSetStorage", {buffer_builder, kPool, kPoolSize, triangle_bytes}) != BIWA_NSO_OK ||
        call("nvnBufferInitialize", {kBuffer, buffer_builder}) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        call("nvnBufferBuilderSetStorage", {buffer_builder, kPool, vertex_offset, triangle_bytes}) != BIWA_NSO_OK ||
        call("nvnBufferInitialize", {kBuffer, buffer_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnBufferMap", {kBuffer}) != BIWA_NSO_OK || cpu.x[0] != vertices ||
        call("nvnBufferGetAddress", {kBuffer}) != BIWA_NSO_OK || cpu.x[0] != vertices) {
        std::cerr << "The vertex buffer must fit its pool and resolve to a guest address\n";
        return false;
    }

    const std::uint64_t empty = 0;
    if (call("nvnWindowBuilderSetDefaults", {window_builder}) != BIWA_NSO_OK ||
        call("nvnWindowBuilderSetDevice", {window_builder, kDevice}) != BIWA_NSO_OK ||
        !Write(&memory, target_pointer, &kTexture, sizeof(kTexture)) ||
        call("nvnWindowBuilderSetTextures", {window_builder, 1, target_pointer}) != BIWA_NSO_OK ||
        !Write(&memory, target_pointer, &empty, sizeof(empty)) ||
        call("nvnWindowInitialize", {kWindow, window_builder}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnCommandBufferInitialize", {kCommand, kDevice}) != BIWA_NSO_OK || cpu.x[0] != 1 ||
        call("nvnCommandBufferFinalize", {kCommand}) != BIWA_NSO_OK ||
        call("nvnCommandBufferInitialize", {kCommand, kDevice}) != BIWA_NSO_OK || cpu.x[0] != 1) {
        std::cerr << "Window builders should copy the selected texture and finalized storage should be reusable\n";
        return false;
    }

    if (call("nvnCommandBufferPushDebugGroupDynamic", {kCommand, label_address}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferBeginRecording", {kCommand}) != BIWA_NSO_OK ||
        call("nvnCommandBufferPushDebugGroupDynamic", {kCommand, label_address}) != BIWA_NSO_OK ||
        call("nvnCommandBufferSaveZCullData", {kCommand, vertices, 32}) != BIWA_NSO_OK ||
        call("nvnCommandBufferRestoreZCullData", {kCommand, vertices, triangle_bytes + 1}) !=
            BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferRestoreZCullData", {kCommand, vertices, 32}) != BIWA_NSO_OK ||
        call("nvnCommandBufferPopDebugGroupId", {kCommand, 0}) != BIWA_NSO_OK) {
        std::cerr << "Debug annotations and ZCull transfers must validate the active recording and its resources\n";
        return false;
    }

    if (!Write(&memory, target_pointer, &kTexture, sizeof(kTexture)) ||
        call("nvnCommandBufferSetRenderTargets", {kCommand, 1, target_pointer}) != BIWA_NSO_OK ||
        call("nvnCommandBufferDrawArrays", {kCommand, 4, 0, 3}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferBindUniformBuffer", {kCommand, 6, 0, vertices, 16}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferBindUniformBuffer", {kCommand, 0, 14, vertices, 16}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferBindUniformBuffer", {kCommand, 0, 13, vertices + 4, 16}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferBindUniformBuffer", {kCommand, 0, 13, vertices, 16}) != BIWA_NSO_OK ||
        call("nvnBufferFinalize", {kBuffer}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferBindUniformBuffer", {kCommand, 0, 13, 0, 0}) != BIWA_NSO_OK ||
        call("nvnCommandBufferBindVertexBuffer", {kCommand, 0, vertices + 4, triangle_bytes}) !=
            BIWA_NSO_HOST_CALLBACK_FAILED ||
        !nvn.failure() || nvn.failure()->code() != biwa::Errc::kInvalidArgument ||
        call("nvnCommandBufferBindVertexBuffer", {kCommand, 1, vertices, triangle_bytes}) != BIWA_NSO_OK ||
        call("nvnCommandBufferBindVertexBuffer", {kCommand, 1, 0, 0}) != BIWA_NSO_OK ||
        call("nvnCommandBufferBindVertexBuffers", {kCommand, 15, 2, 0}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferBindVertexBuffer", {kCommand, 0, vertices, triangle_bytes}) != BIWA_NSO_OK ||
        call("nvnCommandBufferDrawArrays", {kCommand, 4, 1, 3}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnBufferFinalize", {kBuffer}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnCommandBufferEndRecording", {kCommand}) != BIWA_NSO_OK) {
        std::cerr << "Drawing must stay within stream zero and recording must hold the bound buffer live\n";
        return false;
    }
    const auto vertex_setup = cpu.x[0];
    if (call("nvnBufferFinalize", {kBuffer}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        call("nvnDeviceFinalizeCommandHandle", {kDevice, vertex_setup}) != BIWA_NSO_OK ||
        call("nvnCommandBufferBeginRecording", {kCommand}) != BIWA_NSO_OK ||
        call("nvnCommandBufferBindUniformBuffer", {kCommand, 0, 13, vertices, 16}) != BIWA_NSO_OK ||
        call("nvnCommandBufferEndRecording", {kCommand}) != BIWA_NSO_OK) {
        return false;
    }
    const auto bind = cpu.x[0];
    if (call("nvnCommandBufferBeginRecording", {kCommand}) != BIWA_NSO_OK ||
        call("nvnCommandBufferBindUniformBuffer", {kCommand, 0, 13, 0, 0}) != BIWA_NSO_OK ||
        call("nvnCommandBufferEndRecording", {kCommand}) != BIWA_NSO_OK) {
        return false;
    }
    const auto unbind = cpu.x[0];
    if (call("nvnCommandBufferBeginRecording", {kCommand}) != BIWA_NSO_OK ||
        !Write(&memory, target_pointer, &bind, sizeof(bind)) ||
        call("nvnCommandBufferCallCommands", {kCommand, 1, target_pointer}) != BIWA_NSO_OK ||
        call("nvnDeviceFinalizeCommandHandle", {kDevice, bind}) != BIWA_NSO_OK ||
        call("nvnBufferFinalize", {kBuffer}) != BIWA_NSO_HOST_CALLBACK_FAILED ||
        !Write(&memory, target_pointer, &unbind, sizeof(unbind)) ||
        call("nvnCommandBufferCallCommands", {kCommand, 1, target_pointer}) != BIWA_NSO_OK ||
        call("nvnDeviceFinalizeCommandHandle", {kDevice, unbind}) != BIWA_NSO_OK ||
        call("nvnBufferFinalize", {kBuffer}) != BIWA_NSO_OK ||
        call("nvnCommandBufferEndRecording", {kCommand}) != BIWA_NSO_OK ||
        call("nvnDeviceFinalizeCommandHandle", {kDevice, cpu.x[0]}) != BIWA_NSO_OK) {
        std::cerr << "Called bindings must survive handle finalization until explicitly cleared\n";
        return false;
    }
    return true;
}

bool TestMultipleResources(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, NvnFrame& nvn) {
    constexpr std::uint64_t pool = kMemory + 0x6800;
    constexpr std::uint64_t buffer = kMemory + 0x6900;
    constexpr std::uint64_t window = kMemory + 0x6a00;
    constexpr std::uint64_t command = kMemory + 0x6680;
    constexpr std::uint64_t sync = kMemory + 0x6c00;
    constexpr std::uint64_t view = kMemory + 0x6c40;
    constexpr std::array<std::uint64_t, 2> textures{kMemory + 0x6500, kMemory + 0x65c0};
    constexpr std::uint64_t pool_builder = kMemory + 0x1c0;
    constexpr std::uint64_t texture_builder = kMemory + 0x200;
    constexpr std::uint64_t window_builder = kMemory + 0x280;
    constexpr std::uint64_t buffer_builder = kMemory + 0x300;
    constexpr std::uint64_t data = kMemory + 0x400;
    constexpr auto uniform = kSecondStorage + 0x4000;
    BiwaCpu cpu{};
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> args) {
        const auto invoke = Find(memory, context, lookup, name);
        cpu = {};
        std::ranges::copy(args, cpu.x);
        return invoke && invoke(&cpu, &context) == BIWA_NSO_OK;
    };
    if (!call("nvnMemoryPoolBuilderSetStorage", {pool_builder, kSecondStorage, kSecondSize}) ||
        !call("nvnMemoryPoolBuilderSetFlags", {pool_builder, 0x12}) ||
        !call("nvnMemoryPoolInitialize", {pool, pool_builder}) || cpu.x[0] != 1 ||
        !call("nvnMemoryPoolMap", {pool}) || cpu.x[0] != kSecondStorage ||
        !call("nvnMemoryPoolMap", {kPool}) || cpu.x[0] != kPoolStorage ||
        !call("nvnBufferBuilderSetStorage", {buffer_builder, pool, 0x4000, 16}) ||
        !call("nvnBufferInitialize", {buffer, buffer_builder}) || cpu.x[0] != 1 ||
        !call("nvnDeviceGetTextureHandle", {kDevice, 23, 7}) || cpu.x[0] != (UINT64_C(7) << 20 | 23) ||
        !call("nvnDeviceGetTextureHandle", {kDevice, 0xfffff, 0xfff}) || cpu.x[0] != UINT32_MAX ||
        call("nvnDeviceGetTextureHandle", {kDevice, 0x100000, 0}) ||
        call("nvnDeviceGetTextureHandle", {kDevice, 0, 0x1000})) {
        std::cerr << "Resource identity and texture handles must survive a second initialization\n";
        return false;
    }
    constexpr std::pair<std::string_view, std::size_t> state_sizes[]{
        {"nvnChannelMaskStateSetDefaults", 4}, {"nvnColorStateSetDefaults", 4},
        {"nvnPolygonStateSetDefaults", 4}, {"nvnBlendStateSetDefaults", 8},
        {"nvnDepthStencilStateSetDefaults", 8}, {"nvnMultisampleStateSetDefaults", 24},
        {"nvnVertexAttribStateSetDefaults", 4}, {"nvnVertexStreamStateSetDefaults", 8},
        {"nvnTextureViewSetDefaults", 16},
    };
    const auto end = kSecondStorage + kSecondSize;
    for (const auto& [name, bytes] : state_sizes) {
        if (!call(name, {end - bytes}) || call(name, {end - bytes + 1})) {
            std::cerr << "NVN state must fit exactly in its Switch ABI allocation: " << name << '\n';
            return false;
        }
    }
    if (!call("nvnTextureBuilderSetDefaults", {texture_builder}) ||
        !call("nvnTextureBuilderSetDevice", {texture_builder, kDevice}) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x38}) ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, 48, 32})) {
        return false;
    }
    for (std::size_t i = 0; i < textures.size(); ++i) {
        if (!call("nvnTextureBuilderSetStorage", {texture_builder, pool, 0x2000 * i}) ||
            !call("nvnTextureInitialize", {textures[i], texture_builder}) || cpu.x[0] != 1) {
            std::cerr << "Both textures must initialize in one pool\n";
            return false;
        }
    }
    const std::array<std::uint64_t, 2> zero{};
    constexpr std::array<float, 4> old_clear{0.f, 0.f, 1.f, 1.f};
    constexpr std::array<std::uint32_t, 6> full_texture{0, 0, 0, 48, 32, 1};
    if (!Write(&memory, data + 8, old_clear.data(), sizeof(old_clear)) ||
        !Write(&memory, data + 0x30, full_texture.data(), sizeof(full_texture)) ||
        !call("nvnCommandBufferBeginRecording", {kCommand}) ||
        !call("nvnCommandBufferClearTexture", {kCommand, textures[0], 0, data + 0x30, data + 8, 15}) ||
        !call("nvnCommandBufferEndRecording", {kCommand})) {
        return false;
    }
    const auto old_texture_recording = cpu.x[0];
    if (!call("nvnTextureFinalize", {textures[0]}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, pool, 0}) ||
        !call("nvnTextureInitialize", {textures[0], texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnSyncInitialize", {sync, kDevice}) || cpu.x[0] != 1 ||
        !call("nvnSyncWait", {sync, 0}) || cpu.x[0] != 2 ||
        !call("nvnQueueWaitSync", {kQueue, sync}) || cpu.x[0] != 0 ||
        !call("nvnQueueFenceSync", {kQueue, sync, 0, 1}) ||
        !call("nvnSyncWait", {sync, 0}) || cpu.x[0] != 0 ||
        !call("nvnTextureViewSetDefaults", {view}) ||
        !call("nvnTextureViewSetLevels", {view, 0, 1}) ||
        !call("nvnTextureViewSetLayers", {view, 0, 1}) ||
        !call("nvnTextureViewSetFormat", {view, 0x38}) ||
        !call("nvnTextureViewSetTarget", {view, 1})) {
        std::cerr << "A transient texture must be reusable before its recorded commands submit\n";
        return false;
    }
    if (!Write(&memory, data, textures.data(), sizeof(textures)) ||
        !call("nvnWindowBuilderSetTextures", {window_builder, textures.size(), data}) ||
        !Write(&memory, data, zero.data(), sizeof(zero)) ||
        !call("nvnWindowBuilderSetNativeWindow", {window_builder, 1}) ||
        !call("nvnWindowBuilderSetPresentInterval", {window_builder, 2}) ||
        !call("nvnWindowInitialize", {window, window_builder}) || cpu.x[0] != 1 ||
        !call("nvnWindowGetPresentInterval", {window}) || cpu.x[0] != 2 ||
        !call("nvnWindowSetPresentInterval", {window, 0}) ||
        !call("nvnWindowGetPresentInterval", {window}) || cpu.x[0] != 0 ||
        !call("nvnWindowGetPresentInterval", {kWindow}) || cpu.x[0] != 1 ||
        !call("nvnWindowSetPresentInterval", {window, 5}) ||
        call("nvnWindowSetPresentInterval", {window, 6}) ||
        call("nvnWindowSetPresentInterval", {window, UINT32_MAX}) ||
        call("nvnWindowSetPresentInterval", {kDevice, 1}) ||
        !call("nvnWindowGetPresentInterval", {window}) || cpu.x[0] != 5 ||
        !call("nvnWindowSetPresentInterval", {window, 1}) ||
        !call("nvnCommandBufferInitialize", {command, kDevice}) || cpu.x[0] != 1 ||
        !call("nvnCommandBufferBeginRecording", {command}) ||
        !call("nvnCommandBufferBeginRecording", {kCommand})) {
        std::cerr << "Window texture lists and concurrent command recordings must own their state\n";
        return false;
    }
    context.producer_crop = [](void*, std::uint32_t) { return BiwaWindowCrop{1, 2, 32, 18}; };
    // Window crop is per window. The device controls the origin for both.
    std::array<std::uint32_t, 4> crop{};
    if (!call("nvnWindowGetCrop", {window, data}) || !Read(&memory, data, crop.data(), sizeof(crop)) ||
        crop != std::array{1u, 2u, 32u, 18u} ||
        !call("nvnDeviceGetWindowOriginMode", {kDevice}) || cpu.x[0] != 0 ||
        !call("nvnDeviceSetWindowOriginMode", {kDevice, 1}) ||
        !call("nvnDeviceGetWindowOriginMode", {kDevice}) || cpu.x[0] != 1 ||
        !call("nvnDeviceSetWindowOriginMode", {kDevice, 0}) ||
        !call("nvnWindowSetCrop", {window, 3, 4, 24, 16}) ||
        call("nvnWindowSetCrop", {window, 47, 0, 2, 32}) ||
        call("nvnWindowSetCrop", {window, 0, 0, UINT32_MAX, 32}) ||
        !call("nvnWindowGetCrop", {window, data}) || !Read(&memory, data, crop.data(), sizeof(crop)) ||
        crop != std::array{3u, 4u, 24u, 16u} ||
        !call("nvnWindowGetCrop", {kWindow, data}) || !Read(&memory, data, crop.data(), sizeof(crop)) ||
        crop != std::array{0u, 0u, 48u, 32u} ||
        !call("nvnWindowSetCrop", {window, 0, 0, 0, 0}) ||
        !call("nvnWindowGetCrop", {window, data}) || !Read(&memory, data, crop.data(), sizeof(crop)) ||
        crop != std::array{1u, 2u, 32u, 18u} ||
        !call("nvnWindowSetCrop", {window, 0, 0, 48, 32})) {
        std::cerr << "NVN window crop or device origin mismatch\n";
        return false;
    }
    context.producer_crop = nullptr;
    constexpr std::uint32_t value = 0xfedcba98;
    constexpr auto timestamp_address = uniform + 0x20;
    if (!Write(&memory, data, &value, sizeof(value)) ||
        !call("nvnCommandBufferUpdateUniformBuffer", {kCommand, uniform, 16, 4, sizeof(value), data}) ||
        call("nvnCommandBufferReportCounter", {kCommand, 0, timestamp_address + 1}) ||
        !call("nvnCommandBufferReportCounter", {kCommand, 0, timestamp_address}) ||
        !call("nvnCommandBufferEndRecording", {kCommand})) {
        return false;
    }
    const auto original = cpu.x[0];
    if (!Write(&memory, data, &original, sizeof(original)) ||
        !call("nvnCommandBufferCallCommands", {command, 1, data}) ||
        !Write(&memory, data, zero.data(), sizeof(zero)) ||
        !call("nvnDeviceFinalizeCommandHandle", {kDevice, original}) ||
        call("nvnBufferFinalize", {buffer}) ||
        !call("nvnCommandBufferEndRecording", {command})) {
        std::cerr << "Called commands must own their payload and keep referenced resources live\n";
        return false;
    }
    const auto captured = cpu.x[0];
    const std::array<std::uint64_t, 2> invalid_batch{captured, 0};
    std::uint32_t observed = 0;
    std::array<std::uint64_t, 2> timestamp{};
    if (!Write(&memory, data, invalid_batch.data(), sizeof(invalid_batch)) ||
        call("nvnQueueSubmitCommands", {kQueue, 2, data}) ||
        !Read(&memory, uniform + 4, &observed, sizeof(observed)) || observed != 0 ||
        !Read(&memory, timestamp_address, timestamp.data(), sizeof(timestamp)) || timestamp != zero ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data}) ||
        !Read(&memory, uniform + 4, &observed, sizeof(observed)) || observed != value ||
        !Read(&memory, timestamp_address, timestamp.data(), sizeof(timestamp)) ||
        timestamp != std::array<std::uint64_t, 2>{0, 614400} ||
        !call("nvnDeviceFinalizeCommandHandle", {kDevice, captured}) ||
        !call("nvnBufferFinalize", {buffer})) {
        std::cerr << "Submission must apply owned uniform bytes only after validating all handles\n";
        return false;
    }
    std::uint32_t mask = 0;
    constexpr std::uint32_t adjacent = 0x12345678;
    std::uint32_t guard = 0;
    if (!Write(&memory, data + 4, &adjacent, sizeof(adjacent)) ||
        !call("nvnColorStateSetDefaults", {data}) ||
        !call("nvnColorStateSetBlendEnable", {data, 2, 1}) ||
        !Read(&memory, data, &mask, sizeof(mask)) || !Write(&memory, data + 8, &mask, sizeof(mask)) ||
        !call("nvnColorStateSetDefaults", {data}) ||
        !call("nvnColorStateGetBlendEnable", {data + 8, 2}) || cpu.x[0] != 1 ||
        !Read(&memory, data + 4, &guard, sizeof(guard)) || guard != adjacent) {
        std::cerr << "Color state should copy entirely in guest memory\n";
        return false;
    }
    for (const char* invalid : {"", "# comment", "-1 A", "0 A", "2 A\n1 B", "1 A\n1 B",
                                "1 A+", "1 K", "1 - 0 0", "1 B 0 32768 0 0", "1 - 0 0 0 0 extra"}) {
        std::istringstream input(invalid);
        if (biwa::graphics::ReadInputScript(input)) return false;
    }
    std::istringstream input("# neutral until present 2\n2 A+Plus -32767 0 0 21000 # hold\n4 -\n");
    auto script = biwa::graphics::ReadInputScript(input);
    if (!script) return false;
    nvn.SetPlayback(std::move(*script), 0);
    static std::vector<BiwaPadState> pad_samples;
    context.publish_npad = [](void*, const BiwaPadState* pad) {
        pad_samples.push_back(*pad);
        return true;
    };
    for (std::uint32_t frame = 0; frame < 4; ++frame) {
        const auto i = frame % textures.size();
        std::uint32_t index = UINT32_MAX;
        const std::array<float, 4> clear{i == 0 ? 0.5f : 0.f, i == 1 ? 0.5f : 0.f, 0.f, 1.f};
        if (!call("nvnWindowAcquireTexture", {window, sync, data}) || cpu.x[0] != 0 ||
            !Read(&memory, data, &index, sizeof(index)) || index != i ||
            !call("nvnQueueWaitSync", {kQueue, sync}) || cpu.x[0] != 1) {
            return false;
        }
        if (frame == 0) {
            if (!Write(&memory, data, &old_texture_recording, sizeof(old_texture_recording)) ||
                !call("nvnQueueSubmitCommands", {kQueue, 1, data})) {
                // Headless hosts without a Vulkan device still exercise the object and command ABI.
                return nvn.failure() && nvn.failure()->code() == biwa::Errc::kNotFound;
            }
            if (call("nvnQueuePresentTexture", {kQueue, window, 0}) ||
                !call("nvnDeviceFinalizeCommandHandle", {kDevice, old_texture_recording})) {
                std::cerr << "A submission for the old texture must leave the reused address unchanged\n";
                return false;
            }
        }
        if (!call("nvnTextureViewSetFormat", {view, i == 0 ? 0x25u : 0x38u}) ||
            !Write(&memory, data + 24, &view, sizeof(view)) ||
            !Write(&memory, data, &textures[i], sizeof(textures[i])) ||
            !Write(&memory, data + 8, clear.data(), sizeof(clear)) ||
            !call("nvnCommandBufferBeginRecording", {command}) ||
            !call("nvnCommandBufferSetRenderTargets", {command, 1, data, data + 24}) ||
            !call("nvnTextureViewSetFormat", {view, 0x38}) ||
            !call("nvnCommandBufferClearColor", {command, 0, data + 8, 15}) ||
            !call("nvnCommandBufferEndRecording", {command})) {
            std::cerr << "Frame recording must target the selected texture\n";
            return false;
        }
        const auto handle = cpu.x[0];
        if (!Write(&memory, data, &handle, sizeof(handle)) ||
            !call("nvnQueueSubmitCommands", {kQueue, 1, data})) {
            return false;
        }
        if (!call("nvnQueuePresentTexture", {kQueue, window, i})) {
            if (frame == 0 && nvn.failure() && nvn.failure()->code() == biwa::Errc::kNotFound) {
                return true;  // Headless runners without a Vulkan driver still exercise the object and command ABI.
            }
            return false;
        }
        const biwa::graphics::Rgba8 expected = i == 0 ? biwa::graphics::Rgba8{128, 0, 0, 255}
                                                     : biwa::graphics::Rgba8{0, 188, 0, 255};
        if (nvn.frames() != frame + 1 || !nvn.pixels() || nvn.pixels()->center != expected ||
            !call("nvnDeviceFinalizeCommandHandle", {kDevice, handle})) {
            std::cerr << "The window must rotate textures and present the snapshotted UNORM or sRGB view\n";
            return false;
        }
    }
    nvn.SetPlayback({}, 0);
    context.publish_npad = nullptr;
    if (pad_samples.size() != 4) return false;
    for (unsigned i = 0; i < pad_samples.size(); ++i) {
        const bool held = i == 1 || i == 2;
        const auto& pad = pad_samples[i];
        if (pad.buttons != (held ? 1u | (1u << 10) | (1u << 16) | (1u << 21) : 0u) ||
            pad.sticks[0] != (held ? -32767 : 0) || pad.sticks[1] || pad.sticks[2] ||
            pad.sticks[3] != (held ? 21000 : 0)) return false;
    }
    constexpr std::uint64_t channels = data + 0x60;
    constexpr std::uint64_t color = data + 0x64;
    constexpr std::uint64_t polygon = data + 0x68;
    constexpr std::uint64_t blend = data + 0x70;
    constexpr std::uint64_t depth = data + 0x78;
    constexpr std::uint64_t samples = data + 0x80;
    constexpr biwa::graphics::DrawTriangle triangle{{
        {-1, -1, {255, 0, 255, 128}}, {3, -1, {255, 0, 255, 128}}, {-1, 3, {255, 0, 255, 128}},
    }};
    constexpr std::array<float, 4> blue{0.f, 0.f, 0.5f, 1.f};
    constexpr std::array<float, 4> red{1.f, 0.f, 0.f, 1.f};
    constexpr auto hdr_texture = kMemory + 0x6d00;
    constexpr auto depth_texture = kMemory + 0x7000;
    constexpr auto depth_source = kMemory + 0x7100;
    constexpr auto red_texture = kMemory + 0x7200;
    const auto alpha_ref = [&](float value) {
        const auto invoke = Find(memory, context, lookup, "nvnCommandBufferSetAlphaRef");
        cpu = {};
        cpu.x[0] = command;
        std::memcpy(cpu.v[0], &value, sizeof(value));
        return invoke && invoke(&cpu, &context) == BIWA_NSO_OK;
    };
    const auto clear_depth = [&](float value, std::uint8_t stencil) {
        const auto invoke = Find(memory, context, lookup, "nvnCommandBufferClearDepthStencil");
        cpu = {};
        cpu.x[0] = command;
        cpu.x[1] = 1;
        cpu.x[2] = stencil;
        cpu.x[3] = 0xff;
        std::memcpy(cpu.v[0], &value, sizeof(value));
        return invoke && invoke(&cpu, &context) == BIWA_NSO_OK;
    };
    constexpr auto index_buffer = kMemory + 0x6e00;
    constexpr auto index_address = kSecondStorage + 0x4100;
    constexpr std::array<std::uint32_t, 3> good_indices{1, 2, 3};
    constexpr auto arguments = index_address + 32;
    constexpr std::array<std::uint32_t, 5> indirect{3, 1, 1, UINT32_MAX, 8};
    constexpr std::array<std::uint32_t, 5> invalid{3, 1, UINT32_MAX, 0, 0};
    constexpr std::array<std::uint32_t, 3> bad_indices{1, 2, 4};
    constexpr auto raster_data = data + 0xa0;
    constexpr biwa::graphics::FrameViewport viewport{0.5f, 0.5f, 48.f, 32.f};
    constexpr biwa::graphics::FrameRect scissor{20, 12, 8, 8};
    constexpr std::array<float, 2> depth_range{1.f, 0.f};
    constexpr std::array<float, 2> prepass_depth{0.25f, 0.25f};
    constexpr std::array<float, 4> blend_constants{0.f, 0.f, 0.f, 128.f / 255.f};
    constexpr std::array<float, 4> instance_color{0.f, 0.f, 0.f, 0.125f};
    constexpr std::array<std::byte, 16> overwritten{};
    constexpr auto readback = kSecondStorage + 0x4800;
    constexpr std::array<std::uint32_t, 6> read_region{0, 0, 0, 2, 2, 1};
    constexpr std::array<std::uint32_t, 6> upload_region{7, 8, 0, 2, 2, 1};
    constexpr biwa::graphics::Rgba8 row_guard{13, 42, 100, 254};
    std::array<biwa::graphics::Rgba8, 7> rows;
    rows.fill(row_guard);
    constexpr std::array<std::uint32_t, 6> hdr_region{0, 0, 0, 1, 1, 1};
    constexpr std::array<std::uint32_t, 6> depth_region{0, 0, 0, 24, 16, 1};
    if (!call("nvnTextureBuilderSetFormat", {texture_builder, 0x35}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, pool, 0x2000}) ||
        !call("nvnTextureInitialize", {depth_texture, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnTextureGetZCullStorageSize", {depth_texture}) || cpu.x[0] != 288 ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, 24, 16}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, pool, 0x3000}) ||
        !call("nvnTextureInitialize", {depth_source, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x3f}) ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, 1, 1}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, pool, 0x5000}) ||
        !call("nvnTextureInitialize", {hdr_texture, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x01}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, pool, 0x5200}) ||
        !call("nvnTextureInitialize", {red_texture, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnBufferBuilderSetStorage", {buffer_builder, pool, 0x4000, sizeof(triangle)}) ||
        !call("nvnBufferInitialize", {buffer, buffer_builder}) || cpu.x[0] != 1 ||
        !call("nvnBufferBuilderSetStorage", {buffer_builder, pool, 0x4100, 32 + sizeof(indirect)}) ||
        !call("nvnBufferInitialize", {index_buffer, buffer_builder}) || cpu.x[0] != 1 ||
        !Write(&memory, index_address, &bad_indices, sizeof(bad_indices)) ||
        !Write(&memory, uniform, &triangle, sizeof(triangle)) ||
        !call("nvnQueueAcquireTexture", {kQueue, window, data}) || cpu.x[0] != 0 ||
        !Write(&memory, data, &textures[0], sizeof(textures[0])) ||
        !Write(&memory, data + 8, blue.data(), sizeof(blue)) ||
        !Write(&memory, data + 0x30, hdr_region.data(), sizeof(hdr_region)) ||
        !Write(&memory, data + 0x48, full_texture.data(), sizeof(full_texture)) ||
        !Write(&memory, raster_data, depth_region.data(), sizeof(depth_region)) ||
        !call("nvnCommandBufferBeginRecording", {command}) ||
        !call("nvnCommandBufferSetRenderTargets", {command, 0, 0, 0, depth_texture}) ||
        !clear_depth(0.75f, 0x11) ||
        !call("nvnCommandBufferSetRenderTargets", {command, 0, 0, 0, depth_source}) ||
        // The later GREATER test can only pass if a depth-only draw replaces
        // the far clear with 0.25 while preserving the stencil clear.
        !clear_depth(1.f, 0x1a) ||
        !call("nvnCommandBufferBindVertexBuffer", {command, 0, uniform, sizeof(triangle)}) ||
        !call("nvnDepthStencilStateSetDefaults", {depth}) ||
        !call("nvnDepthStencilStateSetDepthWriteEnable", {depth, 1}) ||
        !call("nvnDepthStencilStateSetDepthTestEnable", {depth, 1}) ||
        !call("nvnDepthStencilStateSetDepthFunc", {depth, 8}) ||
        !call("nvnCommandBufferBindDepthStencilState", {command, depth}) ||
        !Write(&memory, data + 0x18, &prepass_depth, sizeof(prepass_depth)) ||
        !call("nvnCommandBufferSetDepthRanges", {command, 0, 1, data + 0x18}) ||
        !call("nvnCommandBufferDrawArraysInstanced", {command, 4, 0, 3, 0, 1}) ||
        !call("nvnCommandBufferCopyTextureToTexture", {command, depth_source, 0, raster_data,
                                                      depth_texture, 0, data + 0x48, 0}) ||
        !call("nvnCommandBufferBarrier", {command, 2}) ||
        !call("nvnCommandBufferClearTexture", {command, hdr_texture, 0, data + 0x30, data + 8, 15}) ||
        !call("nvnCommandBufferBarrier", {command, 1}) ||
        !call("nvnCommandBufferCopyTextureToTexture", {command, hdr_texture, 0, data + 0x30,
                                                      textures[0], 0, data + 0x48, 1}) ||
        !Write(&memory, data + 8, red.data(), sizeof(red)) ||
        !call("nvnCommandBufferClearTexture", {command, red_texture, 0, data + 0x30, data + 8, 15}) ||
        !call("nvnCommandBufferCopyTextureToTexture", {command, red_texture, 0, data + 0x30,
                                                      textures[0], 0, data + 0x30, 0}) ||
        !Write(&memory, readback, rows.data(), sizeof(rows)) ||
        !Write(&memory, raster_data, read_region.data(), sizeof(read_region)) ||
        !call("nvnCommandBufferSetCopyRowStride", {command, 12}) ||
        !call("nvnCommandBufferSetCopyImageStride", {command, 24}) ||
        call("nvnCommandBufferCopyTextureToBuffer", {command, textures[0], 0, raster_data, end - 19, 0}) ||
        !call("nvnCommandBufferCopyTextureToBuffer", {command, textures[0], 0, raster_data, readback + 4, 0}) ||
        !Write(&memory, readback + 64, rows.data(), sizeof(rows)) ||
        !Write(&memory, raster_data, upload_region.data(), sizeof(upload_region)) ||
        call("nvnCommandBufferCopyBufferToTexture", {command, end - 19, textures[0], 0, raster_data, 0}) ||
        !call("nvnCommandBufferCopyBufferToTexture", {command, readback + 4, textures[0], 0, raster_data, 0}) ||
        !call("nvnCommandBufferCopyTextureToBuffer", {command, textures[0], 0, raster_data, readback + 68, 0}) ||
        // The red texel starts in the top left of this offset 2x2 region.
        // Read a mirrored copy through the NVN ABI before any presentation.
        call("nvnCommandBufferCopyTextureToTexture", {command, textures[0], 0, raster_data,
                                                     textures[1], 0, raster_data, 0x10}) ||
        call("nvnCommandBufferCopyTextureToTexture", {command, textures[0], 0, raster_data,
                                                     textures[0], 0, raster_data, 8}) ||
        !Write(&memory, readback + 128, rows.data(), sizeof(rows)) ||
        !call("nvnCommandBufferCopyTextureToTexture", {command, textures[0], 0, raster_data,
                                                      textures[1], 0, raster_data, 8}) ||
        !call("nvnCommandBufferCopyTextureToBuffer", {command, textures[1], 0, raster_data, readback + 132, 0}) ||
        !Write(&memory, readback + 192, rows.data(), sizeof(rows)) ||
        !call("nvnCommandBufferCopyTextureToTexture", {command, textures[0], 0, raster_data,
                                                      textures[1], 0, raster_data, 5}) ||
        !call("nvnCommandBufferCopyTextureToBuffer", {command, textures[1], 0, raster_data, readback + 196, 0}) ||
        !call("nvnCommandBufferSetCopyRowStride", {command, 0}) ||
        !call("nvnCommandBufferSetCopyImageStride", {command, 0}) ||
        !call("nvnCommandBufferEndRecording", {command})) {
        return false;
    }
    const auto background = cpu.x[0];
    if (!call("nvnTextureFinalize", {hdr_texture}) || !call("nvnTextureFinalize", {depth_source}) ||
        !Write(&memory, data + 24, &background, sizeof(background)) ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data + 24}) ||
        !call("nvnDeviceFinalizeCommandHandle", {kDevice, background}) ||
        !call("nvnCommandBufferBeginRecording", {command}) ||
        !call("nvnCommandBufferSetRenderTargets", {command, 1, data, 0, depth_texture}) ||
        !call("nvnCommandBufferBindVertexBuffer", {command, 0, uniform, sizeof(triangle)}) ||
        !call("nvnPolygonStateSetDefaults", {polygon}) ||
        !call("nvnPolygonStateSetCullFace", {polygon, 2}) ||
        !call("nvnPolygonStateSetFrontFace", {polygon, 0}) ||
        !call("nvnCommandBufferBindPolygonState", {command, polygon}) ||
        !call("nvnPolygonStateSetDefaults", {polygon}) ||
        !call("nvnCommandBufferDrawArrays", {command, 4, 0, 3}) ||
        !call("nvnPolygonStateSetCullFace", {polygon, 2}) ||
        !call("nvnCommandBufferBindPolygonState", {command, polygon}) ||
        !call("nvnChannelMaskStateSetDefaults", {channels}) ||
        !call("nvnChannelMaskStateSetChannelMask", {channels, 0, 1, 0, 0, 0}) ||
        !call("nvnCommandBufferBindChannelMaskState", {command, channels}) ||
        !call("nvnChannelMaskStateSetDefaults", {channels}) ||
        !call("nvnColorStateSetDefaults", {color}) ||
        alpha_ref(std::numeric_limits<float>::infinity()) || !alpha_ref(0.75f) ||
        !call("nvnColorStateSetBlendEnable", {color, 0, 1}) ||
        !call("nvnCommandBufferBindColorState", {command, color}) ||
        !call("nvnColorStateSetDefaults", {color}) ||
        !call("nvnBlendStateSetDefaults", {blend}) ||
        !call("nvnBlendStateSetBlendFunc", {blend, 0x63, 1, 2, 1}) ||
        !call("nvnCommandBufferBindBlendState", {command, blend}) ||
        !call("nvnBlendStateSetDefaults", {blend}) ||
        !call("nvnDepthStencilStateSetDefaults", {depth}) ||
        !call("nvnDepthStencilStateSetDepthWriteEnable", {depth, 0}) ||
        !call("nvnDepthStencilStateSetDepthTestEnable", {depth, 1}) ||
        !call("nvnDepthStencilStateSetDepthFunc", {depth, 5}) ||
        !call("nvnDepthStencilStateSetStencilTestEnable", {depth, 1}) ||
        !call("nvnDepthStencilStateSetStencilFunc", {depth, 3, 3}) ||
        !call("nvnCommandBufferBindDepthStencilState", {command, depth}) ||
        !call("nvnCommandBufferSetStencilValueMask", {command, 3, 0xff}) ||
        !call("nvnCommandBufferSetStencilRef", {command, 3, 0x1a}) ||
        !call("nvnMultisampleStateSetDefaults", {samples}) ||
        !call("nvnCommandBufferBindMultisampleState", {command, samples}) ||
        !Write(&memory, raster_data, &viewport, sizeof(viewport)) ||
        !call("nvnCommandBufferSetViewports", {command, 0, 1, raster_data}) ||
        !Write(&memory, raster_data, &scissor, sizeof(scissor)) ||
        !call("nvnCommandBufferSetScissors", {command, 0, 1, raster_data}) ||
        !Write(&memory, raster_data, &depth_range, sizeof(depth_range)) ||
        !call("nvnCommandBufferSetDepthRanges", {command, 0, 1, raster_data}) ||
        !Write(&memory, raster_data, &blend_constants, sizeof(blend_constants)) ||
        !call("nvnCommandBufferSetBlendColor", {command, raster_data}) ||
        !Write(&memory, raster_data, &overwritten, sizeof(overwritten)) ||
        !call("nvnCommandBufferDrawElementsBaseVertex", {command, 5, 2, 3, index_address, UINT32_MAX}) ||
        // A zero-instance draw must not dereference its unused index address.
        !call("nvnCommandBufferDrawElementsInstanced", {command, 5, 2, 3, 0, 0, 7, 0}) ||
        call("nvnCommandBufferDrawElementsInstanced", {command, 5, 2, 3, index_address, 0, 7, UINT32_MAX}) ||
        !call("nvnBlendStateSetBlendFunc", {blend, 0x63, 2, 2, 1}) ||
        !call("nvnCommandBufferBindBlendState", {command, blend}) ||
        !Write(&memory, raster_data, &instance_color, sizeof(instance_color)) ||
        !call("nvnCommandBufferSetBlendColor", {command, raster_data}) ||
        !call("nvnCommandBufferDrawElementsInstanced", {command, 5, 2, 3, index_address, UINT32_MAX, 7, 1}) ||
        call("nvnCommandBufferDrawElementsIndirect", {command, 5, 2, index_address, arguments + 4}) ||
        !Write(&memory, arguments, &invalid, sizeof(invalid)) ||
        !call("nvnCommandBufferDrawElementsIndirect", {command, 5, 2, index_address + 12, arguments}) ||
        // The wrong stencil reference cannot reject a color-only draw. Reattach
        // depth without rebinding state and reject one draw per failing test.
        !call("nvnCommandBufferSetStencilRef", {command, 3, 0x1b}) ||
        !call("nvnCommandBufferSetRenderTargets", {command, 1, data}) ||
        !call("nvnCommandBufferDrawElementsBaseVertex", {command, 5, 2, 3, index_address, UINT32_MAX}) ||
        !call("nvnCommandBufferSetRenderTargets", {command, 1, data, 0, depth_texture}) ||
        !call("nvnCommandBufferDrawElementsBaseVertex", {command, 5, 2, 3, index_address, UINT32_MAX}) ||
        !call("nvnCommandBufferSetStencilRef", {command, 3, 0x1a}) ||
        !Write(&memory, raster_data, &prepass_depth, sizeof(prepass_depth)) ||
        !call("nvnCommandBufferSetDepthRanges", {command, 0, 1, raster_data}) ||
        !call("nvnCommandBufferDrawElementsBaseVertex", {command, 5, 2, 3, index_address, UINT32_MAX}) ||
        !call("nvnCommandBufferEndRecording", {command})) {
        std::cerr << "NVN command recording must accept copied pipeline state\n";
        return false;
    }
    const auto raster_recording = cpu.x[0];
    if (!Write(&memory, data, &raster_recording, sizeof(raster_recording)) ||
        !call("nvnTextureFinalize", {depth_texture}) ||
        call("nvnBufferFinalize", {index_buffer}) ||
        call("nvnQueueSubmitCommands", {kQueue, 1, data}) ||
        !Write(&memory, index_address, &good_indices, sizeof(good_indices)) ||
        // The indirect draw must reject a wrapping first index and re-read both buffers on retry.
        call("nvnQueueSubmitCommands", {kQueue, 1, data}) ||
        !Write(&memory, index_address + 16, &good_indices, sizeof(good_indices)) ||
        !Write(&memory, arguments, &indirect, sizeof(indirect)) ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data}) ||
        // Inspect the R8 blit at raw row zero before presenting the same
        // texture from the lower-left origin below.
        !call("nvnDeviceSetWindowOriginMode", {kDevice, 1}) ||
        !call("nvnQueuePresentTexture", {kQueue, window, 0}) ||
        !call("nvnDeviceFinalizeCommandHandle", {kDevice, raster_recording}) ||
        !call("nvnBufferFinalize", {index_buffer})) {
        std::cerr << "The second submission must render and present successfully\n";
        return false;
    }
    // Texture copies preserve raw row order regardless of presentation origin.
    decltype(rows) roundtrip{};
    if (!Read(&memory, readback + 64, roundtrip.data(), sizeof(roundtrip)) ||
        !Read(&memory, readback, rows.data(), sizeof(rows)) || roundtrip != rows || rows[0] != row_guard || rows[3] != row_guard ||
        rows[6] != row_guard || rows[1] != biwa::graphics::Rgba8{255, 0, 0, 255} ||
        rows[2] != rows[4] || rows[4] != rows[5] || rows[2][2] < 187 || rows[2][2] > 188 ||
        rows[2] != biwa::graphics::Rgba8{0, 0, rows[2][2], 255}) {
        std::cerr << "Texture readback lost its region, row order or command-time pitch\n";
        return false;
    }
    auto mirrored = rows;
    std::swap(mirrored[1], mirrored[4]);
    if (!Read(&memory, readback + 128, roundtrip.data(), sizeof(roundtrip)) || roundtrip != mirrored) {
        std::cerr << "NVN MIRROR_Y must reverse rows within the copy rectangle\n";
        return false;
    }
    mirrored = rows;
    std::swap(mirrored[1], mirrored[2]);
    if (!Read(&memory, readback + 192, roundtrip.data(), sizeof(roundtrip)) || roundtrip != mirrored) {
        std::cerr << "NVN MIRROR_X with linear filtering must reverse columns\n";
        return false;
    }
    const std::uint8_t blitted_blue = nvn.pixels() ? nvn.pixels()->center[2] : 0;
    // Two instances and one color-only draw add 0.125 each to red over the base draw's 128/255.
    // Allow adjacent sRGB values after blending into an 8-bit attachment.
    const auto red_channel = nvn.pixels() ? nvn.pixels()->center[0] : std::uint8_t{};
    if (!nvn.pixels() || blitted_blue < 187 || blitted_blue > 188 || std::abs(red_channel - 241) > 1 ||
        nvn.pixels()->center != biwa::graphics::Rgba8{red_channel, 0, blitted_blue, 255} ||
        nvn.pixels()->corner != biwa::graphics::Rgba8{255, 0, 0, 255}) {
        std::cerr << "The draw must test copied depth and stencil and preserve the HDR and R8 blits\n";
        if (nvn.pixels()) {
            for (const auto pixel : {nvn.pixels()->center, nvn.pixels()->corner}) {
                for (auto channel : pixel) {
                    std::cerr << static_cast<unsigned>(channel) << ' ';
                }
                std::cerr << '\n';
            }
        }
        return false;
    }
    if (!call("nvnQueueAcquireTexture", {kQueue, window, data}) ||
        !call("nvnQueuePresentTexture", {kQueue, window, 1}) ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 188, 0, 255}) {
        std::cerr << "An acquired image can present its preserved contents without another submission\n";
        return false;
    }
    if (!call("nvnDeviceSetWindowOriginMode", {kDevice, 0}) ||
        !call("nvnQueueAcquireTexture", {kQueue, window, data}) ||
        !call("nvnQueuePresentTexture", {kQueue, window, 0}) ||
        !nvn.pixels() || nvn.pixels()->corner != biwa::graphics::Rgba8{0, 0, blitted_blue, 255} ||
        !call("nvnQueueAcquireTexture", {kQueue, window, data}) ||
        !call("nvnQueuePresentTexture", {kQueue, window, 1}) ||
        !call("nvnWindowSetCrop", {window, 0, 0, 1, 1}) ||
        !call("nvnQueueAcquireTexture", {kQueue, window, data}) ||
        !call("nvnQueuePresentTexture", {kQueue, window, 0}) ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 0, 0, 255} ||
        nvn.pixels()->corner != biwa::graphics::Rgba8{0, 0, 0, 255}) {
        std::cerr << "Origin or crop did not apply to the preserved window image\n";
        return false;
    }
    return true;
}

bool TestCache(const std::filesystem::path& directory) {
    using namespace biwa::graphics;
    const auto root = directory / std::format("cache-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    const biwa::Sha256Digest key{7};
    const DiskCache cache(root, {1});
    MaxwellShader shader{};
    shader.stage = ShaderStage::kCompute;
    shader.compute = MaxwellComputeLayout{{2, 1, 1}, 64};
    shader.spirv = {0x07230203, 0x00010300, 0, 2, 0, 1u << 16}; // Header and OpNop, codec only.
    shader.images[5].read = true;
    shader.buffers[30].write = true;
    shader.uniform_words.push_back({3, 64});
    shader.indexed_uniform_slots = {2};
    shader.sampled_2d.set(31);
    shader.sampled_2d_array.set(7);
    shader.sampled_3d.set(4);
    shader.varyings.set(127);
    shader.folded_inputs.set(64);
    if (!cache.SaveShader(key, shader) || DiskCache(root, {2}).LoadShader(key) || cache.LoadShader({8})) return false;
    auto loaded = cache.LoadShader(key);
    if (!loaded || loaded->spirv != shader.spirv || loaded->uniform_words != shader.uniform_words ||
        !loaded->compute || loaded->compute->local_size != shader.compute->local_size ||
        loaded->compute->shared_bytes != 64 || !loaded->images[5].read || !loaded->buffers[30].write ||
        loaded->varyings != shader.varyings || loaded->folded_inputs != shader.folded_inputs ||
        loaded->sampled_3d != shader.sampled_3d ||
        loaded->sampled_2d != shader.sampled_2d || loaded->sampled_2d_array != shader.sampled_2d_array ||
        loaded->indexed_uniform_slots != shader.indexed_uniform_slots) return false;
    const auto corrupt = [&](std::string_view extension) {
        for (const auto& file : std::filesystem::recursive_directory_iterator(root)) {
            if (file.path().extension() != extension) continue;
            auto bytes = biwa::ReadFileBytes(file.path());
            if (!bytes || bytes->empty()) return false;
            bytes->back() ^= std::byte{1};
            return biwa::WriteFileAtomic(file.path(), *bytes).has_value();
        }
        return false;
    };
    if (!corrupt(".shader") || cache.LoadShader(key)) return false;
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 2 && !corrupt(".bin")) return false;
        auto frame = VulkanFrame::Create(FrameMode::kOffscreen, {32, 32}, FramePipeline::kPositionColor);
        if (!frame) return frame.error().code() == biwa::Errc::kNotFound;
        frame->ConfigureCache(root);
        if (frame->cache_stats().pipeline_loaded != (pass == 1) ||
            (frame->cache_stats().pipeline_bytes_loaded != 0) != (pass == 1)) return false;
        std::array<std::byte, 24> cube{};
        const auto upload = [&] {
            return frame->UploadCube(10, {1, 1}, FrameColorFormat::kRgba8, 1, 6, 0, 0, 6, cube) &&
                   frame->UploadVolume(11, {1, 1}, 6, cube);
        };
        if (!upload() || !upload() || frame->cache_stats().image_bytes_reused != 48) return false;
        cube.back() = std::byte{1};
        if (!upload() || frame->cache_stats().image_bytes_reused != 48) return false;
        frame->ReleaseTexture(10);
        frame->ReleaseTexture(11);
        if (!upload() || frame->cache_stats().image_bytes_reused != 48) return false;
        // An intervening subregion write invalidates the previous full upload's snapshot.
        const FrameCopyRegion full{12, {2, 1}, FrameColorFormat::kRgba8Srgb, 0, 0, {2, 1}};
        const FrameCopyRegion pixel{12, {2, 1}, FrameColorFormat::kRgba8Srgb, 1, 0, {1, 1}};
        const std::vector<std::byte> pair{std::byte{19}, {}, {}, std::byte{255},
                                          std::byte{95}, {}, {}, std::byte{255}};
        if (!frame->UploadTexture(full, pair) || !frame->UploadTexture(full, pair) ||
            frame->cache_stats().image_bytes_reused != 56 ||
            !frame->UploadTexture(pixel, std::span(pair).first(4))) return false;
        auto changed = frame->ReadTexture(full);
        if (!changed || changed->size() != pair.size() || changed->at(0) != pair[0] || changed->at(4) != pair[0] ||
            !frame->UploadTexture(full, pair) || frame->cache_stats().image_bytes_reused != 56 ||
            frame->ReadTexture(full) != pair || frame->cache_stats().image_bytes_hashed != 0) return false;
        // Reusing the texture ID after release must repopulate the new allocation.
        frame->ReleaseTexture(12);
        if (!frame->UploadTexture(full, pair) || frame->cache_stats().image_bytes_reused != 56 ||
            frame->ReadTexture(full) != pair) return false;
        if (pass == 0) {
            // Other live slices leave less than 16 MiB for this full image.
            // The fallback still deduplicates uploads and notices a late edit.
            const FrameCopyRegion large{13, {2048, 2048}, FrameColorFormat::kRgba8, 0, 0, {2048, 2048}};
            std::vector<std::byte> pixels(16 * 1024 * 1024);
            if (!frame->UploadTexture(large, pixels) || !frame->UploadTexture(large, pixels) ||
                frame->cache_stats().image_bytes_reused != 56 + pixels.size() ||
                frame->cache_stats().image_bytes_hashed != 2 * pixels.size()) return false;
            pixels.back() = std::byte{127};
            if (!frame->UploadTexture(large, pixels) || frame->ReadTexture(large) != pixels) return false;
            frame->ReleaseTexture(13);
        }
        DrawTriangle triangle{{{-1, -1, {}}, {3, -1, {}}, {-1, 3, {}}}};
        for (const auto value : {255, 255, 0}) {
            const Rgba8 color{static_cast<std::uint8_t>(value), 0, 0, 255};
            for (auto& vertex : triangle) vertex.color = color;
            const auto rendered = frame->Render({0, 0, 255, 255}, std::span(&triangle, 1));
            if (!rendered || !*rendered || (*rendered)->center != color) return false;
        }
        if (frame->cache_stats().buffer_bytes_reused != sizeof(triangle)) return false;
        const auto counts = frame->render_stats();
        if (counts.passes != 3 || !counts.barriers || !counts.pipelines || counts.pipeline_ms < 0) return false;
    }
    std::filesystem::remove_all(root);
    return true;
}

bool TestFrameDump(const std::filesystem::path& directory) {
    using namespace biwa::graphics;
    constexpr FrameExtent extent{8, 4};
    auto frame = VulkanFrame::Create(FrameMode::kOffscreen, extent, FramePipeline::kClearOnly, 2,
                                     FrameColorFormat::kRgba8, directory);
    if (!frame) {
        if (frame.error().code() == biwa::Errc::kNotFound) {
            return true;
        }
        std::cerr << frame.error() << '\n';
        return false;
    }
    for (const auto* name : {"frame-00000001.ppm", "frame-00000002.ppm",
                             "frame-00000003.ppm", "frame-00000004.ppm"}) {
        std::filesystem::remove(directory / name);
    }
    constexpr Rgba8 black{0, 0, 0, 255};
    constexpr Rgba8 color{255, 128, 64, 255};
    if (!frame->Clear(black) || !frame->Clear(color) || !frame->Clear({255, 128, 64, 128}) ||
        !frame->Clear(black) || std::filesystem::exists(directory / "frame-00000001.ppm") ||
        std::filesystem::exists(directory / "frame-00000003.ppm") ||
        std::filesystem::exists(directory / "frame-00000004.ppm")) {
        std::cerr << "Frame dumps must skip black frames and identical RGB presentations\n";
        return false;
    }
    constexpr std::string_view header = "P6\n8 4\n255\n";
    const auto file = biwa::ReadFileBytes(directory / "frame-00000002.ppm");
    if (!file || file->size() != header.size() + extent.width * extent.height * 3 ||
        std::memcmp(file->data(), header.data(), header.size()) != 0) {
        std::cerr << "Frame dump must be a full-resolution binary PPM\n";
        return false;
    }
    // The last clear was black, so a previous nonblack frame cannot match.
    const auto hash = biwa::Sha256Of(*file);
    if (frame->LastDumpMatches(hash) || !frame->Clear(color) ||
        !frame->LastDumpMatches(hash) || frame->LastDumpMatches({})) return false;
    for (std::size_t i = header.size(); i < file->size(); i += 3) {
        if (std::memcmp(file->data() + i, color.data(), 3) != 0) {
            std::cerr << "Frame dump must preserve the presented RGB channels\n";
            return false;
        }
    }
    return true;
}

bool TestDisplayBlit() {
    using namespace biwa::graphics;
    constexpr auto unorm = FrameColorFormat::kRgba8, srgb = FrameColorFormat::kRgba8Srgb;
    for (const auto target : {unorm, srgb}) {
        const FrameExtent extent = target == srgb ? FrameExtent{64, 18} : FrameExtent{32, 32};
        auto frame = VulkanFrame::Create(FrameMode::kDisplayReadback, extent, FramePipeline::kClearOnly, 2, target);
        if (!frame) return frame.error().code() == biwa::Errc::kNotFound;
        for (const auto source : {unorm, srgb}) {
            const auto key = source == srgb ? 2u : 1u;
            const std::array<FrameCommand, 1> pass{
                FramePass{key, {16, 9}, source, source, FrameClearColor{0.25f, 0.5f, 0.75f, 1.f}}};
            if (!frame->SubmitCommands(pass, {}, {})) return false;
            const auto pixels = frame->PresentTexture(key);
            if (!pixels || !*pixels || (*pixels)->corner != Rgba8{0, 0, 0, 255}) return false;
            const Rgba8 expected = source == srgb ? Rgba8{137, 188, 225, 255} : Rgba8{64, 128, 191, 255};
            for (int i = 0; i < 4; ++i) {
                if (std::abs((*pixels)->center[i] - expected[i]) > 1) {
                    std::cerr << "Display blit changed encoded color channel " << i << " from "
                              << int(expected[i]) << " to " << int((*pixels)->center[i]) << "\n";
                    return false;
                }
            }
        }
    }
    return true;
}

bool TestPresentation() {
    using namespace biwa::graphics;
    constexpr FrameExtent full{1920, 1080}, half{1280, 360};
    constexpr auto format = FrameColorFormat::kRgba8;
    auto frame = VulkanFrame::Create(FrameMode::kOffscreen, full);
    if (!frame) return frame.error().code() == biwa::Errc::kNotFound;
    // Rows [0,360) are red and [360,720) green. Blue outside the crop
    // must never bleed into the scaled region, even at the first texel.
    const std::array<FrameCommand, 5> commands{
        FramePass{1, full, format, format, FrameClearColor{0, 0, 1, 1}},
        FramePass{2, half, format, format, FrameClearColor{1, 0, 0, 1}},
        FramePass{3, half, format, format, FrameClearColor{0, 1, 0, 1}},
        FrameCopy{{2, half, format, 0, 0, half}, {1, full, format, 0, 0, half}},
        FrameCopy{{3, half, format, 0, 0, half}, {1, full, format, 0, 360, half}},
    };
    if (!frame->SubmitCommands(commands, {}, {})) return false;
    for (bool lower : {true, false}) {
        auto result = frame->PresentTexture(1, 0, 2, {FrameRect{0, 0, 1280, 720}, lower});
        if (!result || !*result) return false;
        const auto& pixels = **result;
        if (pixels.corner != (lower ? Rgba8{0, 255, 0, 255} : Rgba8{255, 0, 0, 255}) ||
            std::abs(pixels.center[lower ? 0 : 1] - 213) > 1 ||
            std::abs(pixels.center[lower ? 1 : 0] - 43) > 1 || pixels.center[2] || pixels.center[3] != 255) {
            std::cerr << "Window origin, crop or linear interpolation mismatch\n";
            return false;
        }
    }
    const auto offset = frame->PresentTexture(1, 0, 2, {FrameRect{80, 360, 640, 360}, true});
    const auto square = frame->PresentTexture(1, 0, 2, {FrameRect{0, 0, 360, 360}, true});
    const auto raw = frame->PresentTexture(1);
    return offset && *offset && (*offset)->corner == Rgba8{0, 255, 0, 255} &&
           square && *square && (*square)->corner == Rgba8{0, 0, 0, 255} &&
           (*square)->center == Rgba8{255, 0, 0, 255} &&
           raw && *raw && (*raw)->corner == Rgba8{255, 0, 0, 255} && (*raw)->center == Rgba8{0, 255, 0, 255};
}

bool TestComputeVolumeAndStorage() {
    using namespace biwa::graphics;
    auto frame = VulkanFrame::Create(FrameMode::kOffscreen, {8, 8});
    if (!frame) return frame.error().code() == biwa::Errc::kNotFound;
    // Select slice 1 of a two-slice volume. Round trip the red component
    // through local memory, then update a byte and atomically increment a word.
    constexpr auto code = std::to_array<std::uint64_t>({
        0, 0x4c9807800c870000, 0x4c9807800c970001, 0x0103f0000007f002,
        0, 0x0103f0000007f003, 0x0103f4000007f004, 0xd940008080470206,
        0, 0xef5400000007ff06, 0xef4410000007ff09, 0xeedc200000070009,
        0, 0x010000000ab7f005, 0xeed8200000570005, 0x010000000027f005,
        0, 0xed0300008057000a, 0xeedc200000c7000a, 0xe30000000007000f,
    });
    auto shader = TranslateMaxwellCompute(std::as_bytes(std::span(code)), biwa::test::kResourcesLayout, {});
    if (!shader || !shader->sampled_3d[0] || !shader->buffers[17].read || !shader->buffers[17].write) return false;
    FrameDispatch job{{1, 1, 1}, std::make_shared<MaxwellShader>(std::move(*shader))};
    job.constants.resize(kMaxwellComputeDriverWords);
    constexpr auto member = kMaxwellBufferBase + 4 * 17;
    job.constants[member] = 0x2000;
    job.constants[member + 2] = 16;
    job.buffers[17] = FrameBufferData{0x2000, std::vector<std::byte>(16)};
    const std::array<std::uint32_t, 4> initial{0, 0x12345678, 7, 0};
    std::memcpy(job.buffers[17].bytes.data(), initial.data(), sizeof(initial));
    job.volumes[0] = FrameVolumeSample{8, {0, 0, 0}, 0, 0};
    std::array<std::byte, 8> texels{};
    texels[4] = std::byte{255};
    if (!frame->UploadVolume(8, {1, 1}, 2, texels)) return false;
    const std::array<FrameCommand, 1> commands{job};
    std::vector<FrameBufferData> writes;
    if (const auto status = frame->SubmitCommands(commands, {}, {}, &writes); !status) {
        std::cerr << status.error() << '\n';
        return false;
    }
    constexpr std::array<std::uint32_t, 4> expected{0x3f800000, 0x1234ab78, 9, 7};
    return writes.size() == 1 && writes[0].bytes.size() == sizeof(expected) &&
           !std::memcmp(writes[0].bytes.data(), expected.data(), sizeof(expected));
}

bool TestComputeDepth() {
    using namespace biwa::graphics;
    auto frame = VulkanFrame::Create(FrameMode::kOffscreen, {8, 8});
    if (!frame) return frame.error().code() == biwa::Errc::kNotFound;
    constexpr auto code = std::to_array<std::uint64_t>({
        0, 0x4c9807800c870000, 0x4c9807800c970001, 0x0103f0000007f002,
        0, 0xd820008ff0270202, 0xeedc200000070002, 0xe30000000007000f,
    });
    auto shader = TranslateMaxwellCompute(std::as_bytes(std::span(code)), biwa::test::kResourcesLayout, {});
    if (!shader || !shader->sampled_2d[0] || shader->cubes.any() || !shader->buffers[17].write) return false;
    FrameDispatch job{{1, 1, 1}, std::make_shared<MaxwellShader>(std::move(*shader))};
    job.constants.resize(kMaxwellComputeDriverWords);
    constexpr auto member = kMaxwellBufferBase + 4 * 17;
    job.constants[member] = 0x2000;
    job.constants[member + 2] = 4;
    job.buffers[17] = FrameBufferData{0x2000, std::vector<std::byte>(4)};
    job.depth_samples[0] = FrameDepthSample{5, {8, 8}, {0, 0}};
    const std::array<FrameCommand, 2> commands{FrameDepthClear{{5, {8, 8}}, 0.375f, 0, {}}, job};
    std::vector<FrameBufferData> writes;
    const auto submit = frame->SubmitCommands(commands, {}, {}, &writes);
    if (!submit) {
        std::cerr << submit.error() << '\n';
        return false;
    }
    if (writes.size() != 1 || writes[0].address != 0x2000 || writes[0].bytes.size() != 4) return false;
    float value;
    std::memcpy(&value, writes[0].bytes.data(), sizeof(value));
    if (!(value > 0.374999f && value < 0.375001f)) return false;

    // The same binding point can instead be a color texel fetch. Query
    // dimensions first, before the instruction that identifies the 2D view.
    constexpr auto fetch = std::to_array<std::uint64_t>({
        0, 0x4c9807800c870000, 0x4c9807800c970001, 0xdf4800818047ff04,
        0, 0xda40008ffff7ff02, 0xeedc200000070002, 0xe30000000007000f,
    });
    auto color = TranslateMaxwellCompute(std::as_bytes(std::span(fetch)), biwa::test::kResourcesLayout, {});
    if (!color || !color->sampled_2d[0] || color->cubes.any()) return false;
    job.shader = std::make_shared<MaxwellShader>(std::move(*color));
    job.depth_samples[0].reset();
    job.color_samples.push_back({.slot = 0, .texture = 9, .extent = {1, 1}, .format = FrameColorFormat::kRgba8,
        .view_format = FrameColorFormat::kRgba8, .levels = 1, .layers = 1, .level_count = 1,
        .swizzle = 2 | (3 << 3) | (4 << 6) | (5 << 9),
        .load = [](unsigned, unsigned) { return std::vector<std::byte>(4, std::byte{255}); }});
    const std::array<FrameCommand, 1> sample{job};
    writes.clear();
    if (!frame->SubmitCommands(sample, {}, {}, &writes) || writes.size() != 1 || writes[0].bytes.size() != 4) return false;
    std::memcpy(&value, writes[0].bytes.data(), sizeof(value));
    return value == 1.f;
}

bool TestHdrBlit() {
    using namespace biwa::graphics;
    auto frame = VulkanFrame::Create(FrameMode::kOffscreen, {8, 8});
    if (!frame) {
        if (frame.error().code() == biwa::Errc::kNotFound) {
            return true;
        }
        std::cerr << frame.error() << '\n';
        return false;
    }
    constexpr auto hdr = FrameColorFormat::kR11G11B10Float;
    constexpr FrameExtent source_size{4, 2}, tile_size{2, 2}, output_size{8, 8};
    constexpr FrameCopyRegion source{1, source_size, hdr, 1, 0, {2, 2}};
    constexpr FrameCopyRegion destination{3, output_size, hdr, 2, 2, {4, 4}};
    constexpr FrameCopy readback{{3, output_size, hdr, 0, 0, output_size},
        {4, output_size, FrameColorFormat::kRgba8, 0, 0, output_size}};
    const auto expect = [&](std::span<const FrameCommand> commands, bool linear) {
        if (const auto submit = frame->SubmitCommands(commands, {}, {}); !submit) {
            std::cerr << submit.error() << '\n';
            return false;
        }
        const auto pixels = frame->PresentTexture(4);
        if (!pixels) {
            std::cerr << pixels.error() << '\n';
            return false;
        }
        if (!*pixels) {
            return false;
        }
        const auto center = (*pixels)->center;
        const bool matching = linear
            ? center[0] >= 127 && center[0] <= 128 && center[1] == 0 &&
              center[2] >= 191 && center[2] <= 192 && center[3] == 255
            : center == Rgba8{255, 255, 0, 255};
        if (!matching || (*pixels)->corner != Rgba8{0, 255, 0, 255}) {
            std::cerr << "HDR blit must scale the cropped source and preserve pixels outside the destination\n";
            return false;
        }
        return true;
    };
    // The center sample sees one quarter of the 2.0 red texel and three
    // quarters of blue. Clamping to UNORM before scaling would halve the red.
    const std::array<FrameCommand, 6> linear{
        FramePass{1, source_size, hdr, hdr, FrameClearColor{2, 0, 0, 1}},
        FramePass{2, tile_size, hdr, hdr, FrameClearColor{0, 0, 1, 1}},
        FramePass{3, output_size, hdr, hdr, FrameClearColor{0, 1, 0, 1}},
        FrameCopy{{2, tile_size, hdr, 0, 0, tile_size}, {1, source_size, hdr, 2, 0, tile_size}},
        FrameCopy{.source = source, .destination = destination, .linear = true},
        readback,
    };
    const std::array<FrameCommand, 4> nearest{
        FramePass{2, tile_size, hdr, hdr, FrameClearColor{1, 1, 0, 1}},
        FrameCopy{{2, tile_size, hdr, 0, 0, {1, 1}}, {1, source_size, hdr, 1, 0, {1, 1}}},
        FrameCopy{.source = source, .destination = destination, .flip_x = true, .flip_y = true},
        readback,
    };
    return expect(linear, true) && expect(nearest, false);
}

bool TestSampledGraphics(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, NvnFrame& nvn,
                         std::ostringstream& stats) {
    if (!nvn.pixels()) {
        return true;
    }
    nvn.EnableStats(stats);
    constexpr auto texture_builder = kMemory + 0x200;
    constexpr auto pool_builder = kMemory + 0x1c0;
    constexpr auto buffer_builder = kMemory + 0x600;
    constexpr auto sampler_builder = kMemory + 0x800;
    constexpr auto view = kMemory + 0x840;
    constexpr auto data = kMemory + 0x880;
    constexpr auto secondary = kMemory + 0xe650;
    constexpr auto gpu = kMemory + 0xe000, packaged = kMemory + 0xe100;
    constexpr auto sampler = kMemory + 0xe200, descriptors = kMemory + 0xe300, samplers = kMemory + 0xe340;
    constexpr auto shader_pool = kMemory + 0xe380, program = kMemory + 0xe500;
    constexpr auto vertex = kResourceStorage, fragment = vertex + 0x1000;
    constexpr auto vertices = kPoolStorage + 0x3000;
    constexpr auto attrib = kMemory + 0x980, stream = kMemory + 0x988;
    constexpr auto packaged_pool = kMemory + 0xe780, packaged_storage = kResourceStorage + 0x5000;
    constexpr auto kGpuOffset = 0x3800;
    constexpr std::array<std::uint32_t, 20> vertex_header{
        0x00060461, 0, 0, 0, 0x000ff000, 0, 3, 0, 0, 0, 0, 0, 0x00007000, 0, 0, 0, 0, 0, 0, 0};
    // Load all four position components, including Vulkan's implicit Z and W.
    constexpr std::array<std::uint64_t, 8> vertex_code{0, 0xefd9ff800807ff00,
        0xeff1ff800707ff00, 0xe30000000007000f, 0, 0, 0, 0};
    const auto write_stage = [&](auto addr, const auto& header, const auto& code) {
        constexpr std::uint32_t magic = 0x12345678;
        std::array<std::uint32_t, 0x708 / 4> control{};
        control[0] = 0x98761234;
        control[0x20 / 4] = sizeof(control);
        control[0x704 / 4] = 0x30 + sizeof(header) + sizeof(code);
        return Write(&memory, addr, &magic, sizeof(magic)) &&
               Write(&memory, addr + 0x30, header.data(), sizeof(header)) &&
               Write(&memory, addr + 0x80, code.data(), sizeof(code)) &&
               Write(&memory, addr + 0x200, control.data(), sizeof(control));
    };
    BiwaCpu cpu{};
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> registers) {
        const auto address = Resolve(memory, context, lookup, name);
        const auto invoke = Slot(context, address);
        cpu = {};
        cpu.pc = address;
        std::ranges::copy(registers, cpu.x);
        if (!invoke || invoke(&cpu, &context) != BIWA_NSO_OK ||
            ((name.ends_with("Initialize") || name == "nvnProgramSetShaders") && !cpu.x[0])) {
            std::cerr << "Graphics sampling failed at " << name << '\n';
            if (nvn.failure()) {
                std::cerr << *nvn.failure() << '\n';
            }
            return false;
        }
        return true;
    };
    constexpr std::array stages{vertex, vertex + 0x200, fragment, fragment + 0x200};
    // The 16x16 BC1 base mip takes one GOB. The second mip's block at (1, 1)
    // is at byte 8 + 16 inside its GOB, with an opaque red RGB565 endpoint.
    constexpr auto bc_red = UINT64_C(0xf800f800);
    constexpr auto gobs = UINT64_C(0x1000700000000);
    constexpr std::array<biwa::graphics::DrawVertex, 3> triangle{{
        {-1.f, -1.f, {}}, {3.f, -1.f, {}}, {-1.f, 3.f, {}},
    }};
    constexpr std::array red_to_blue{4u, 3u, 2u, 5u};
    constexpr std::array green{0.f, 1.f, 0.f, 1.f};
    constexpr std::array blue_clear{0.125f, 0.f, 0.f, 1.f};
    constexpr std::array region{0u, 0u, 0u, 16u, 16u, 1u};
    if (!write_stage(vertex, vertex_header, vertex_code) || !write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !Write(&memory, data + 0x40, &gobs, sizeof(gobs)) ||
        !Write(&memory, data + 0x60, green.data(), sizeof(green)) ||
        !Write(&memory, data + 0x80, region.data(), sizeof(region)) ||
        !Write(&memory, data + 0xa0, &kTexture, sizeof(kTexture)) ||
        !Write(&memory, data + 0xb0, blue_clear.data(), sizeof(blue_clear)) ||
        !Write(&memory, vertices, triangle.data(), sizeof(triangle)) ||
        !Write(&memory, packaged_storage + 512 + 24, &bc_red, sizeof(bc_red)) ||
        !call("nvnMemoryPoolBuilderSetDefaults", {pool_builder}) ||
        !call("nvnMemoryPoolBuilderSetDevice", {pool_builder, kDevice}) ||
        !call("nvnMemoryPoolBuilderSetFlags", {pool_builder, 0x52}) ||
        !call("nvnMemoryPoolBuilderSetStorage", {pool_builder, kResourceStorage, 0x5000}) ||
        !call("nvnMemoryPoolInitialize", {shader_pool, pool_builder}) ||
        !call("nvnProgramInitialize", {program, kDevice}) ||
        !call("nvnProgramSetShaders", {program, 2, data}) ||
        !call("nvnBufferBuilderSetDefaults", {buffer_builder}) ||
        !call("nvnBufferBuilderSetDevice", {buffer_builder, kDevice}) ||
        !call("nvnBufferBuilderSetStorage", {buffer_builder, kPool, 0x3000, 0x400}) ||
        !call("nvnBufferInitialize", {kBuffer, buffer_builder}) ||
        !call("nvnTextureBuilderSetDefaults", {texture_builder}) ||
        !call("nvnTextureBuilderSetDevice", {texture_builder, kDevice}) ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, 16, 16}) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x25}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, kPool, kGpuOffset}) ||
        !call("nvnTextureInitialize", {gpu, texture_builder}) ||
        !call("nvnMemoryPoolBuilderSetFlags", {pool_builder, 0x21}) ||
        !call("nvnMemoryPoolBuilderSetStorage", {pool_builder, packaged_storage, 0x1000}) ||
        !call("nvnMemoryPoolInitialize", {packaged_pool, pool_builder}) ||
        !call("nvnMemoryPoolMap", {packaged_pool}) || cpu.x[0] != 0 ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x42}) ||
        !call("nvnTextureBuilderSetLevels", {texture_builder, 2}) ||
        !call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, data + 0x40}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, packaged_pool, 0}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnSamplerBuilderSetDefaults", {sampler_builder}) ||
        !call("nvnSamplerBuilderSetDevice", {sampler_builder, kDevice}) ||
        !call("nvnSamplerInitialize", {sampler, sampler_builder}) ||
        !call("nvnTexturePoolInitialize", {descriptors, kPool, 0, 258}) ||
        !call("nvnSamplerPoolInitialize", {samplers, shader_pool, 0x2800, 258}) ||
        !call("nvnSamplerPoolRegisterSampler", {samplers, 256, sampler}) ||
        !call("nvnVertexAttribStateSetDefaults", {attrib}) ||
        !call("nvnVertexAttribStateSetFormat", {attrib, 0x16, 0}) ||
        !call("nvnVertexStreamStateSetDefaults", {stream}) ||
        !call("nvnVertexStreamStateSetStride", {stream, sizeof(triangle[0])}) ||
        !call("nvnTextureViewSetDefaults", {view}) ||
        !call("nvnTextureViewSetLevels", {view, 1, 1}) ||
        !call("nvnTextureViewSetFormat", {view, 0x46}) ||
        !call("nvnTextureViewSetSwizzle", {view, red_to_blue[0], red_to_blue[1], red_to_blue[2], red_to_blue[3]}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 257, gpu, 0}) ||
        !call("nvnCommandBufferInitialize", {secondary, kDevice})) {
        return false;
    }
    bool sparse = false;
    unsigned first_vertex = 0;
    bool indexed_draw = false;
    bool repeat_draw = false;
    std::uint64_t active_depth = 0;
    unsigned attrib_count = 8;
    constexpr auto inputs = kMemory + 0xa00, bindings = kMemory + 0xa40, ranges = kMemory + 0xa80;
    bool storage_read = false, fragment_mask = false;
    bool inherit_targets = false, unbind_targets = false, omit_viewport = false;
    bool indexed_banks = false;
    constexpr auto shadow_program = kMemory + 0xec00;
    bool shadow_first = false;
    bool mixed_depth = false;
    constexpr auto depth_state = kMemory + 0xae0;
    bool blend_mask = false;
    unsigned alpha_compare = 8;
    float reference = 0;
    const auto bind_alpha = [&](std::uint64_t command) {
        constexpr auto color = kMemory + 0xac0;
        if (!call("nvnColorStateSetDefaults", {color}) ||
            !call("nvnColorStateSetAlphaTest", {color, alpha_compare}) ||
            !call("nvnColorStateSetBlendEnable", {color, 0, blend_mask}) ||
            !call("nvnCommandBufferBindColorState", {command, color})) return false;
        if (blend_mask) {
            constexpr auto blend = color + 8;
            if (!call("nvnBlendStateSetDefaults", {blend}) ||
                !call("nvnBlendStateSetBlendFunc", {blend, 5, 6, 2, 6}) ||
                !call("nvnCommandBufferBindBlendState", {command, blend})) return false;
        }
        const auto invoke = Find(memory, context, lookup, "nvnCommandBufferSetAlphaRef");
        cpu = {};
        cpu.x[0] = command;
        std::memcpy(cpu.v[0], &reference, sizeof(reference));
        return invoke && invoke(&cpu, &context) == BIWA_NSO_OK;
    };
    bool dual_target = false;
    bool expect_cube_mismatch = false;
    enum class SelectorBinding { kLocal, kCaller, kInherit, kClear };
    auto selector_binding = SelectorBinding::kLocal;
    std::uint32_t permutation = 0;
    constexpr auto storage_address = kPoolStorage + 0x3420;
    const auto run = [&](unsigned texture_id, bool clear_gpu, bool inherit = false, bool reuse_queue = false) {
        // Exercise both a complete secondary draw and a setup-only secondary.
        // In the latter case the fragment stage and render target belong to the caller.
        const auto draw_command = clear_gpu ? kCommand : secondary;
        const auto target_command = inherit_targets ? (clear_gpu ? secondary : kCommand) : draw_command;
        if (!call("nvnCommandBufferBeginRecording", {kCommand}) ||
            (clear_gpu && !call("nvnCommandBufferClearTexture", {kCommand, gpu, 0, data + 0x80, data + 0x60, 15})) ||
            (!reuse_queue && !call("nvnCommandBufferSetTexturePool", {kCommand, descriptors})) ||
            (!reuse_queue && !call("nvnCommandBufferSetSamplerPool", {kCommand, samplers})) ||
            (clear_gpu && !call("nvnCommandBufferBindProgram", {kCommand, program, 2})) ||
            !call("nvnCommandBufferBeginRecording", {secondary}) ||
            !call("nvnCommandBufferSetRenderTargets", {target_command, dual_target ? 2u : 1u, data + 0xa0, 0, active_depth, 0}) ||
            (dual_target && (
                !call("nvnCommandBufferClearColor", {draw_command, 1, data + 0x60, 15}) ||
                !call("nvnChannelMaskStateSetDefaults", {data + 0xe0}) ||
                !call("nvnChannelMaskStateSetChannelMask", {data + 0xe0, 1, 0, 0, 1, 0}) ||
                !call("nvnCommandBufferBindChannelMaskState", {draw_command, data + 0xe0}))) ||
            !call("nvnCommandBufferClearColor", {target_command, 0, data + 0xb0, 15}) ||
            (unbind_targets && !omit_viewport && !call("nvnCommandBufferSetViewport", {kCommand, 2, 3, 12, 8})) ||
            (unbind_targets && !call("nvnCommandBufferSetRenderTargets", {secondary, 0})) ||
            !bind_alpha(draw_command) ||
            !call("nvnCommandBufferBindProgram", {secondary, program, clear_gpu ? 1u : 3u}) ||
            !call("nvnCommandBufferBindVertexAttribState", {secondary, sparse ? attrib_count : 1u, sparse ? inputs : attrib}) ||
            !call("nvnCommandBufferBindVertexStreamState", {secondary, sparse ? 2u : 1u, sparse ? bindings : stream}) ||
            (!sparse && !call("nvnCommandBufferBindVertexBuffer", {secondary, 0, vertices, sizeof(triangle) + first_vertex * sizeof(triangle[0])})) ||
            (sparse && (!call("nvnCommandBufferBindVertexBuffers", {draw_command, 0, 2, ranges}) ||
                        !call("nvnCommandBufferBindVertexBuffer", {secondary, 1, vertices + 24, 8}))) ||
            (permutation && (!Write(&memory, data + 0xd8, &permutation, 4) ||
                !call("nvnCommandBufferBindUniformBuffer", {secondary, 0, 9, vertices + 256, 4}) ||
                !call("nvnCommandBufferUpdateUniformBuffer", {secondary, vertices + 256, 4, 0, 4, data + 0xd8}))) ||
            (indexed_banks && (
                !call("nvnCommandBufferBindUniformBuffer", {secondary, 1, 1, vertices + 256, 4}) ||
                !call("nvnCommandBufferBindUniformBuffer", {secondary, 1, 12, vertices + 512, 4}) ||
                (selector_binding == SelectorBinding::kLocal &&
                 !call("nvnCommandBufferBindUniformBuffer", {secondary, 1, 0, vertices + 768, 4})) ||
                (selector_binding == SelectorBinding::kCaller &&
                 !call("nvnCommandBufferBindUniformBuffer", {kCommand, 1, 0, vertices + 512, 4})) ||
                (selector_binding == SelectorBinding::kClear &&
                 !call("nvnCommandBufferBindUniformBuffer", {secondary, 1, 0, 0, 0})))) ||
            (fragment_mask && !call("nvnCommandBufferBindStorageBuffer", {clear_gpu ? secondary : kCommand, 1, 0, storage_address, 32})) ||
            (storage_read && (!call("nvnCommandBufferBindStorageBuffer", {secondary, 0, 0, storage_address, 32}) ||
                              !call("nvnCommandBufferBindUniformBuffer", {secondary, 0, 3, vertices, sizeof(triangle)}))) ||
            !call("nvnDeviceGetTextureHandle", {kDevice, texture_id, 256})) {
            return false;
        }
        const auto texture_handle = cpu.x[0];
        // Exercise inheritance in both directions and replace a stale parent binding.
        const auto bind_command = inherit ? (clear_gpu ? secondary : kCommand) : draw_command;
        if ((inherit && clear_gpu && !call("nvnCommandBufferBindTexture", {kCommand, 1, 0, 0x100000ff})) ||
            !Write(&memory, data + 0xc0, &texture_handle, sizeof(texture_handle)) ||
            (!reuse_queue && !call("nvnCommandBufferBindTextures", {bind_command, 1, 0, 1, data + 0xc0})) ||
            (!clear_gpu && !(unbind_targets ? call("nvnCommandBufferDrawArraysInstanced", {secondary, 5, 0, 3, 0, 2})
                                              : call("nvnCommandBufferDrawArrays", {secondary, 4, 0, 3}))) ||
            !call("nvnCommandBufferEndRecording", {secondary})) {
            return false;
        }
        const auto called = cpu.x[0];
        if (!Write(&memory, data + 0xc0, &called, sizeof(called)) ||
            !call("nvnCommandBufferCallCommands", {kCommand, 1, data + 0xc0}) ||
            !call("nvnDeviceFinalizeCommandHandle", {kDevice, called}) ||
            (mixed_depth && (
                !call("nvnDepthStencilStateSetDefaults", {depth_state}) ||
                !call("nvnDepthStencilStateSetDepthTestEnable", {depth_state, 1}) ||
                !call("nvnDepthStencilStateSetDepthWriteEnable", {depth_state, 1}) ||
                !call("nvnDepthStencilStateSetDepthFunc", {depth_state, 1}) ||  // NEVER preserves the clear.
                !call("nvnCommandBufferBindDepthStencilState", {kCommand, depth_state}) ||
                !call("nvnCommandBufferDrawArrays", {kCommand, 4, 0, 3}) ||
                !call("nvnDepthStencilStateSetDefaults", {depth_state}) ||
                !call("nvnCommandBufferBindDepthStencilState", {kCommand, depth_state}))) ||
            (shadow_first && (
                !call("nvnCommandBufferBindProgram", {kCommand, shadow_program, 2}) ||
                !call("nvnDeviceGetTextureHandle", {kDevice, 256, 257}) ||
                !call("nvnCommandBufferBindTexture", {kCommand, 1, 0, cpu.x[0]}) ||
                !call("nvnCommandBufferDrawArrays", {kCommand, 4, 0, 3}) ||
                !call("nvnCommandBufferBarrier", {kCommand, 0x10}) ||
                !call("nvnCommandBufferBindProgram", {kCommand, program, 2}) ||
                !call("nvnCommandBufferBindTexture", {kCommand, 1, 0, texture_handle}))) ||
            (clear_gpu && !sparse && !(indexed_draw
                ? call("nvnCommandBufferDrawElementsBaseVertex", {kCommand, 4, 2, 3, vertices + 128, first_vertex})
                : call("nvnCommandBufferDrawArrays", {kCommand, 4, first_vertex, 3}))) ||
            (repeat_draw && (!call("nvnCommandBufferBarrier", {kCommand, 0x10}) ||
                             !call("nvnCommandBufferDrawArrays", {kCommand, 4, 0, 3}))) ||
            (clear_gpu && sparse && !call("nvnCommandBufferDrawArraysInstanced", {kCommand, 4, 0, 3, 1, 1})) ||
            !call("nvnCommandBufferEndRecording", {kCommand})) {
            return false;
        }
        const auto handle = cpu.x[0];
        if (!Write(&memory, data + 0xc0, &handle, sizeof(handle))) return false;
        if (expect_cube_mismatch) {
            cpu = {};
            cpu.pc = Resolve(memory, context, lookup, "nvnQueueSubmitCommands");
            const auto submit = Slot(context, cpu.pc);
            cpu.x[0] = kQueue;
            cpu.x[1] = 1;
            cpu.x[2] = data + 0xc0;
            return submit && submit(&cpu, &context) == BIWA_NSO_HOST_CALLBACK_FAILED && nvn.failure() &&
                   nvn.failure()->message().find("slot 0 sampler type disagrees") != std::string::npos &&
                   call("nvnDeviceFinalizeCommandHandle", {kDevice, handle});
        }
        return call("nvnQueueSubmitCommands", {kQueue, 1, data + 0xc0}) &&
               call("nvnQueuePresentTexture", {kQueue, kWindow, 0}) &&
               call("nvnQueueAcquireTexture", {kQueue, kWindow, data + 0xd0}) && cpu.x[0] == 0 &&
               call("nvnDeviceFinalizeCommandHandle", {kDevice, handle});
    };
    for (const auto& [id, clear, expected] : std::array{
             std::tuple{256u, false, biwa::graphics::Rgba8{0, 0, 255, 255}},
             std::tuple{257u, true, biwa::graphics::Rgba8{0, 255, 0, 255}},
             std::tuple{257u, false, biwa::graphics::Rgba8{0, 255, 0, 255}}}) {
        if (!run(id, clear, true) || !nvn.pixels() || nvn.pixels()->center != expected) {
            std::cerr << "Unexpected fragment after sampling descriptor " << id << " (clear=" << clear << ")";
            if (nvn.pixels()) {
                for (auto byte : nvn.pixels()->center) {
                    std::cerr << ' ' << static_cast<unsigned>(byte);
                }
            }
            std::cerr << '\n';
            return false;
        }
    }
    // The previous queue submission installed descriptor 257. Merely
    // obtaining handle 256 cannot override it or clear the descriptor pools.
    if (!run(256, false, false, true) || !nvn.pixels() ||
        nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) return false;
    // A second draw from the initialized CPU_NO_ACCESS mip must need no guest read.
    const auto saved_read = context.read;
    context.read = [](void* state, std::uint64_t address, void* output, std::size_t size) {
        if (address >= packaged_storage && address < packaged_storage + 0x1000) return false;
        return Read(state, address, output, size);
    };
    const bool reused = run(256, false);
    context.read = saved_read;
    if (!reused || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 0, 255, 255}) return false;
    // Read the active color target twice in one pass. The first draw sees
    // the clear (32 red), the second sees the first draw (96 red).
    auto feedback = biwa::test::kSampledFragment;
    feedback.code[5] = 0x0883e80000070000; // FADD32I.FTZ R0, R0, 0.25
    feedback.code[6] = 0xe30000000007000f;
    const auto before_feedback = nvn.render_stats();
    repeat_draw = true;
    if (!call("nvnTexturePoolRegisterTexture", {descriptors, 257, kTexture, 0}) ||
        !write_stage(fragment, feedback.header, feedback.code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{160, 0, 0, 255} ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 257, gpu, 0})) {
        std::cerr << "Color attachment feedback missed the clear or preceding draw\n";
        return false;
    }
    const auto after_feedback = nvn.render_stats();
    if (after_feedback.merged_barriers != before_feedback.merged_barriers + 1 ||
        after_feedback.color_copies != before_feedback.color_copies + 2) {
        std::cerr << "Attachment-only barrier should fold while retaining both snapshots\n";
        return false;
    }
    repeat_draw = false;
    // A red primary and a blue secondary. The secondary mask preserves
    // green and alpha from its clear. Sample it in the next single-target pass.
    constexpr auto extra = kMemory + 0xe900, extra_builder = kMemory + 0xea00;
    auto dual_header = biwa::test::kSampledFragment.header;
    dual_header[18] = 0xff;
    constexpr auto dual_code = std::to_array<std::uint64_t>({
        0, 0x0103f8000007f000, 0x010000000007f001, 0x010000000007f002,
        0, 0x0103f8000007f003, 0x010000000007f004, 0x010000000007f005,
        0, 0x0103f8000007f006, 0x010000000007f007, 0xe30000000007000f,
    });
    dual_target = true;
    if (!call("nvnTextureBuilderSetDefaults", {extra_builder}) ||
        !call("nvnTextureBuilderSetDevice", {extra_builder, kDevice}) ||
        !call("nvnTextureBuilderSetSize2D", {extra_builder, 48, 32}) ||
        !call("nvnTextureBuilderSetFormat", {extra_builder, 0x25}) ||
        !call("nvnTextureBuilderSetStorage", {extra_builder, shader_pool, 0x3000}) ||
        !call("nvnTextureInitialize", {extra, extra_builder}) ||
        !Write(&memory, data + 0xa8, &extra, sizeof(extra)) ||
        !write_stage(fragment, dual_header, dual_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 0, 0, 255}) {
        std::cerr << "Dual color draw did not write the primary target\n";
        return false;
    }
    dual_target = false;
    if (!call("nvnTexturePoolRegisterTexture", {descriptors, 257, extra, 0}) ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 255, 255} ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 257, gpu, 0}) ||
        !call("nvnTextureFinalize", {extra})) {
        std::cerr << "Secondary color output did not preserve masked clear components\n";
        return false;
    }
    // In the 8x8 mip only the lower right BC1 block is blue. A signed
    // offset of (+4, -1) moves (.25, .75) into that block.
    constexpr auto offset_code = std::to_array<std::uint64_t>({
        0, 0x0103e8000007f004, 0x0103f4000007f005, 0x010000000f47f006,
        0, 0xc0fa0087a0670400, 0xe30000000007000f, 0,
    });
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, offset_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 0, 255, 255} ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data})) {
        std::cerr << "Fragment constant texel offset mismatch\n";
        return false;
    }
    // Sample white with coverage in R or G. The shader samples (.75, .75), so
    // the lower half of a pitch-linear mask must supply alpha, without a V flip.
    constexpr auto atlas = kMemory + 0xe900, mask_builder = kMemory + 0x300, mask_view = kMemory + 0x380;
    constexpr auto mask_offset = 0x3600u;
    blend_mask = true;
    for (unsigned format : {0x49u, 0x4bu, 1u, 0xdu}) {
        const bool compressed = format >= 0x49;
        const bool green_channel = format == 0x4b || format == 0xd;
        std::array<std::uint8_t, 512> pixels{};
        if (compressed) {
            // BC4 and BC5 use the first endpoint for selector zero.
            pixels[green_channel ? 8 : 0] = 128;
        } else {
            for (unsigned y = 2; y < 4; ++y)
                for (unsigned x = 0; x < 4; ++x)
                    pixels[y * 64 + (green_channel ? 2 * x + 1 : x)] = 128;
        }
        if (!Write(&memory, kPoolStorage + mask_offset, pixels.data(), pixels.size()) ||
            !call("nvnTextureBuilderSetDefaults", {mask_builder}) ||
            !call("nvnTextureBuilderSetDevice", {mask_builder, kDevice}) ||
            !call("nvnTextureBuilderSetSize2D", {mask_builder, 4, 4}) ||
            !call("nvnTextureBuilderSetFormat", {mask_builder, format}) ||
            (!compressed && (!call("nvnTextureBuilderSetFlags", {mask_builder, 0x10}) ||
                             !call("nvnTextureBuilderSetStride", {mask_builder, 64}))) ||
            !call("nvnTextureBuilderSetStorage", {mask_builder, kPool, mask_offset}) ||
            !call("nvnTextureInitialize", {atlas, mask_builder}) ||
            !call("nvnTextureViewSetDefaults", {mask_view}) ||
            !call("nvnTextureViewSetSwizzle", {mask_view, 1, 1, 1, green_channel ? 3u : 2u}) ||
            !call("nvnTexturePoolRegisterTexture", {descriptors, 257, atlas, mask_view}) ||
            !run(257, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{144, 128, 128, 255}) {
            std::cerr << "Sampled coverage or source-alpha blend mismatch for format " << format << '\n';
            return false;
        }
        if (!compressed) {
            pixels.fill(0);
            if (!Write(&memory, kPoolStorage + mask_offset, pixels.data(), pixels.size()) ||
                !run(257, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{32, 0, 0, 255}) {
                std::cerr << "Mapped atlas update was not visible after resubmission\n";
                return false;
            }
        }
        if (!call("nvnTextureFinalize", {atlas})) return false;
    }
    blend_mask = false;
    if (!call("nvnTexturePoolRegisterTexture", {descriptors, 257, gpu, 0})) return false;
    // Two identical triangles share a stream. ClipDistance = VertexIndex - 3
    // must clip the first and keep the second after the stream is rebased.
    constexpr auto index_code = std::to_array<std::uint64_t>({
        0, 0xefd9ff800807ff00, 0xefd87f802fc7ff04, 0x1c0fffffffd70404,
        0, 0x5cb8000000472a04, 0xeff07f802c07ff04, 0xeff1ff800707ff00,
        0, 0xe30000000007000f, 0, 0,
    });
    if (!Write(&memory, vertices + sizeof(triangle), triangle.data(), sizeof(triangle)) ||
        !write_stage(vertex, vertex_header, index_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{32, 0, 0, 255}) {
        std::cerr << "Unexpected VertexIndex at firstVertex zero\n";
        return false;
    }
    first_vertex = 3;
    constexpr std::array vertex_indices{0u, 1u, 2u};
    if (!Write(&memory, vertices + 128, vertex_indices.data(), sizeof(vertex_indices)) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "VertexIndex lost firstVertex during stream rebasing\n";
        return false;
    }
    indexed_draw = true;
    if (!run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255} ||
        !write_stage(vertex, vertex_header, vertex_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data})) {
        std::cerr << "VertexIndex lost indexed baseVertex\n";
        return false;
    }
    indexed_draw = false;
    first_vertex = 0;
    // Switch the same shader and stride from two to three components. The third
    // component must clip the triangle beyond the far plane, then let it through.
    std::array<std::array<float, 3>, 3> xyz{{{-1, -1, 2}, {3, -1, 2}, {-1, 3, 2}}};
    static_assert(sizeof(xyz) == sizeof(triangle));
    if (!call("nvnVertexAttribStateSetFormat", {attrib, 0x22, 0}) ||
        !Write(&memory, vertices, xyz.data(), sizeof(xyz)) || !run(257, false) ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{32, 0, 0, 255}) {
        std::cerr << "RGB32F vertex depth did not clip the triangle\n";
        return false;
    }
    for (auto& v : xyz) v[2] = 0.5f;
    if (!Write(&memory, vertices, xyz.data(), sizeof(xyz)) || !run(257, false) ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "RGB32F vertex depth clipped an in-range triangle\n";
        return false;
    }
    // Same stride, four half floats: Z = 1.5 clips with W = 1 but passes
    // with W = 2. Keep padding before XYZW to check the attribute offset.
    std::array<std::array<std::uint16_t, 6>, 3> half{{
        {0, 0, 0xc000, 0xc000, 0x3e00, 0x3c00},
        {0, 0, 0x4600, 0xc000, 0x3e00, 0x3c00},
        {0, 0, 0xc000, 0x4600, 0x3e00, 0x3c00},
    }};
    static_assert(sizeof(half) == sizeof(triangle));
    if (!call("nvnVertexAttribStateSetFormat", {attrib, 0x29, 4}) ||
        !Write(&memory, vertices, half.data(), sizeof(half)) || !run(257, false) ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{32, 0, 0, 255}) {
        std::cerr << "RGBA16F vertex depth did not clip the triangle\n";
        return false;
    }
    for (auto& v : half) v[5] = 0x4000;
    if (!Write(&memory, vertices, half.data(), sizeof(half)) || !run(257, false) ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "RGBA16F vertex W was not preserved\n";
        return false;
    }
    // TEXS.2D_ARRAY reads layer 1 at (.75, .25). Only that mip's top-right BC1 block is green.
    constexpr auto array_code = std::to_array<std::uint64_t>({
        0, 0x010000000017f004, 0x0103f4000007f005, 0x0103e8000007f006,
        0, 0xd8f2008020670400, 0xe30000000007000f, 0,
    });
    constexpr auto bc_green = UINT64_C(0x07e007e0);
    auto single_layer = array_code;
    single_layer[1] = 0x010000000007f004; // layer zero
    single_layer[3] = 0x0103f4000007f006; // (.75, .75) is the blue block on the ordinary 2D view
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, single_layer) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 0, 255, 255} ||
        !call("nvnTextureFinalize", {packaged}) ||
        !Write(&memory, packaged_storage + 1024 + 512 + 8, &bc_green, sizeof(bc_green)) ||
        !call("nvnTextureBuilderSetTarget", {texture_builder, 4}) ||
        !call("nvnTextureBuilderSetDepth", {texture_builder, 2}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, array_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255} ||
        !call("nvnTextureBuilderSetTarget", {texture_builder, 1}) ||
        !call("nvnTextureBuilderSetDepth", {texture_builder, 1}) ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data})) {
        std::cerr << "Array texture layer or coordinate mismatch\n";
        return false;
    }
    // BC3 uses 16 bytes per block and stores alpha before the RGB565 endpoints.
    constexpr std::array bc3_green{UINT64_C(0x8080), UINT64_C(0x07e007e0)};
    if (!call("nvnTextureFinalize", {packaged}) ||
        !Write(&memory, packaged_storage + 512 + 48, bc3_green.data(), sizeof(bc3_green)) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x48}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnTextureViewSetFormat", {view, 0x48}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 128}) {
        std::cerr << "Sampling the packaged BC3 mip lost its block data or alpha\n";
        return false;
    }
    // Green endpoint 32/63 distinguishes a linear BC3 mip from its sRGB view.
    constexpr std::array bc3_mid{UINT64_C(0x8080), UINT64_C(0x04000400)};
    if (!call("nvnTextureFinalize", {packaged}) ||
        !Write(&memory, packaged_storage + 512 + 48, bc3_mid.data(), sizeof(bc3_mid)) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x44}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnTextureViewSetFormat", {view, 0x44}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels() || std::abs(nvn.pixels()->center[1] - 130) > 1 ||
        nvn.pixels()->center[3] != 128 || !call("nvnTextureViewSetFormat", {view, 0x48}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels() || std::abs(nvn.pixels()->center[1] - 57) > 1 ||
        nvn.pixels()->center[3] != 128) {
        std::cerr << "BC3 linear and sRGB views must preserve alpha and convert green\n";
        return false;
    }
    // The RG8 base mip occupies two GOBs. Fill the next GOB with RG texels to verify mip selection.
    std::array<std::array<std::uint8_t, 2>, 256> rg;
    rg.fill({73, 151});
    if (!call("nvnTextureFinalize", {packaged}) ||
        !Write(&memory, packaged_storage + 1024, rg.data(), sizeof(rg)) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x0d}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnTextureViewSetDefaults", {view}) ||
        !call("nvnTextureViewSetLevels", {view, 1, 1}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{73, 151, 0, 255}) {
        std::cerr << "Unexpected RG8 mip sample";
        if (nvn.pixels()) {
            for (auto byte : nvn.pixels()->center) {
                std::cerr << ' ' << static_cast<unsigned>(byte);
            }
        }
        std::cerr << '\n';
        return false;
    }
    // A negative R clamps to zero on the UNORM target, while +127 is full green.
    rg.fill({192, 127});
    if (!call("nvnTextureFinalize", {packaged}) ||
        !Write(&memory, packaged_storage + 1024, rg.data(), sizeof(rg)) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x0e}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "Unexpected RG8 SNORM mip sample\n";
        return false;
    }
    // Mode 6 with identical endpoints gives RGBA (129, 65, 33, 255) in each 4x4 block.
    constexpr std::array bc7_block{UINT64_C(0xfffe408204102040), UINT64_C(1)};
    std::array<decltype(bc7_block)::value_type, 64> bc7;
    for (std::size_t i = 0; i < bc7.size(); i += bc7_block.size()) {
        std::ranges::copy(bc7_block, bc7.begin() + i);
    }
    if (!call("nvnTextureFinalize", {packaged}) ||
        !Write(&memory, packaged_storage + 512, bc7.data(), sizeof(bc7)) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x4d}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{129, 65, 33, 255}) {
        std::cerr << "Unexpected BC7 UNORM mip sample\n";
        return false;
    }
    if (!call("nvnTextureViewSetFormat", {view, 0x4e}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels()) {
        return false;
    }
    const auto [r, g, b, a] = nvn.pixels()->center;
    if (std::abs(r - 56) > 1 || std::abs(g - 13) > 1 || std::abs(b - 4) > 1 || a != 255) {
        std::cerr << "The BC7 sRGB view did not convert RGB to linear values\n";
        return false;
    }
    // NVN RGB565 stores red in the low five bits and blue in the high five bits.
    std::array<std::uint16_t, 256> rgb565;
    rgb565.fill(31 | (21 << 5));
    if (!call("nvnTextureFinalize", {packaged}) ||
        !Write(&memory, packaged_storage + 1024, rgb565.data(), sizeof(rgb565)) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x3c}) ||
        !call("nvnTextureInitialize", {packaged, texture_builder}) ||
        !call("nvnTextureViewSetFormat", {view, 0x3c}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
        !run(256, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 85, 0, 255}) {
        std::cerr << "Unexpected RGB565 mip sample\n";
        return false;
    }
    // Each base has 5x5 blocks spanning two GOBs. The first mip has
    // 3x3 blocks with partial right and bottom edges.
    for (const auto& [format, x, y] : std::array{
             std::tuple{0x79u, 4u, 4u}, std::tuple{0x87u, 4u, 4u}, std::tuple{0x8au, 6u, 5u},
             std::tuple{0x8bu, 6u, 6u}, std::tuple{0x8du, 8u, 6u}, std::tuple{0x8eu, 8u, 8u},
             std::tuple{0x92u, 10u, 10u}, std::tuple{0x94u, 12u, 12u}}) {
        std::array<std::array<std::uint64_t, 2>, 32> astc;
        astc.fill({UINT64_C(0xfffffffffffffdfc), UINT64_C(0xffff202040408080)});
        if (!call("nvnTextureFinalize", {packaged}) ||
            !Write(&memory, packaged_storage + 1024, astc.data(), sizeof(astc)) ||
            !call("nvnTextureBuilderSetFormat", {texture_builder, format}) ||
            !call("nvnTextureBuilderSetSize2D", {texture_builder, 4 * x + 2, 4 * y + 2}) ||
            !call("nvnTextureInitialize", {packaged, texture_builder}) ||
            !call("nvnTextureViewSetFormat", {view, format}) ||
            !call("nvnTexturePoolRegisterTexture", {descriptors, 256, packaged, view}) ||
            !run(256, false) || !nvn.pixels()) {
            return false;
        }
        const auto [ar, ag, ab, aa] = nvn.pixels()->center;
        const bool unorm = format == 0x79;
        if (std::abs(ar - (unorm ? 128 : 55)) > 1 || std::abs(ag - (unorm ? 64 : 13)) > 1 ||
            std::abs(ab - (unorm ? 32 : 4)) > 1 || aa != 255) {
            std::cerr << "Unexpected ASTC mip sample for format " << format << '\n';
            return false;
        }
    }
    // Noncontiguous banks supply R, G and the value to round. The ISET
    // result reaches B as floating 1.0 or 0.0. Rebind with changed data.
    constexpr std::array<std::uint64_t, 12> bank_fragment{
        0, 0xef9400400007ff00, 0xef9400f00007ff01, 0xef9400300007ff04,
        0, 0x5cb0100000470904, 0x5b5513800ff70402, 0x0103f8000007f003,
        0, 0xe30000000007000f, 0, 0};
    indexed_banks = true;
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, bank_fragment) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !call("nvnProgramSetShaders", {program, 2, data})) return false;
    for (float input : {0.5f, 0.75f, -2.f, 65536.f}) {
        const bool zero = input <= 0.5f;
        const float red = zero ? 0.25f : 0.75f, green_value = 1.f - red;
        const auto expected = zero ? biwa::graphics::Rgba8{64, 191, 255, 255} : biwa::graphics::Rgba8{191, 64, 0, 255};
        if (!Write(&memory, vertices + 256, &red, 4) || !Write(&memory, vertices + 512, &green_value, 4) ||
            !Write(&memory, vertices + 768, &input, 4) || !run(257, true) ||
            !nvn.pixels() || nvn.pixels()->center != expected) {
            std::cerr << "Indexed bank, U16 rounding or ISET readback mismatch for " << input << '\n';
            return false;
        }
    }
    // The draw binds a 2D texture. Only the inactive cube path can run
    // with this binding. Change the selector without rebinding the program.
    constexpr std::array<std::uint64_t, 16> guarded_cube{
        0, 0x0103f8000007f004, 0x5c9807800ff70005, 0x4b63038c0007ff07,
        0, 0x5c9807800ff70006, 0x5c9807800ff70007, 0x5c9807800ff70000,
        0, 0x0103f8000007f001, 0x5c9807800ff70002, 0x0103f8000007f003,
        0, 0xd9a2008020600400, 0xe30000000007000f, 0};
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, guarded_cube) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !call("nvnProgramSetShaders", {program, 2, data})) return false;
    for (int selector : {0, 1, -1}) {
        expect_cube_mismatch = selector > 0;
        if (!Write(&memory, vertices + 768, &selector, 4) || !run(257, true) ||
            (!expect_cube_mismatch && (!nvn.pixels() ||
             nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}))) return false;
    }
    // A called draw must see the caller's replacement, even if the queue
    // held a different range. Reuse the new range and reread its contents.
    const int positive = 1, negative = -1;
    selector_binding = SelectorBinding::kCaller;
    if (!Write(&memory, vertices + 768, &positive, 4) || !Write(&memory, vertices + 512, &negative, 4) ||
        !run(257, false) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) return false;
    selector_binding = SelectorBinding::kInherit;
    expect_cube_mismatch = true;
    if (!Write(&memory, vertices + 512, &positive, 4) || !run(257, false)) return false;
    expect_cube_mismatch = false;
    if (!Write(&memory, vertices + 512, &negative, 4) || !run(257, false)) return false;
    // No proof of an inactive sampler is available after an explicit clear.
    selector_binding = SelectorBinding::kClear;
    expect_cube_mismatch = true;
    if (!run(257, false)) return false;
    selector_binding = SelectorBinding::kInherit;
    expect_cube_mismatch = false;
    if (!run(257, false)) return false;  // Failed submit must not commit the clear.
    indexed_banks = false;
    // Reuse the same fragment program across partial, absent and conditional outputs.
    auto varying_header = biwa::test::kSampledFragment.header;
    varying_header[6] = 0xaa00;
    const auto initialized = nvn.initialized_varyings();
    const auto folded = nvn.folded_varyings();
    const auto linked = nvn.varying_draws();
    if (!write_stage(fragment, varying_header, biwa::test::kVaryingFragment)) return false;
    for (unsigned variant : {0u, 1u, 2u, 3u, 0u}) {
        auto code = biwa::test::kPartialVaryingVertex;
        if (variant == 0) code[9] = 0xe30000000007000f;   // No W store.
        if (variant == 1) code[3] = 0xe30000000007000f;   // No varying stores.
        if (variant == 3) code[10] ^= 1u << 19;           // @!P0 writes zero.
        const auto expected = variant == 3 ? biwa::graphics::Rgba8{64, 64, 0, 0} :
                              variant == 1 ? biwa::graphics::Rgba8{191, 0, 0, 255} :
                                             biwa::graphics::Rgba8{191, 64, 0, 255};
        if (!write_stage(vertex, vertex_header, code) || !Write(&memory, data, stages.data(), sizeof(stages)) ||
            !call("nvnProgramSetShaders", {program, 2, data}) || !run(257, true) ||
            !nvn.pixels() || nvn.pixels()->center != expected) {
            std::cerr << "Interstage default readback mismatch for variant " << variant << '\n';
            return false;
        }
    }
    if (nvn.initialized_varyings() != initialized + 2 || nvn.folded_varyings() != folded + 3 ||
        nvn.varying_draws() != linked + 3) return false;
    // ISETP in slot 9 sets P0 false. Check the integer mask by ANDing
    // it with the bits of 0.25, then check BF directly as a float.
    for (unsigned variant = 0; variant < 3; ++variant) {
        auto code = biwa::test::kPartialVaryingVertex;
        code[10] = 0x50880380e0070005;  // PSET.AND.AND R5, P0, PT, PT
        if (variant) code[10] |= 1ull << 15;  // !P0
        if (variant == 2) code[10] |= 1ull << 44;  // BF
        code[11] = variant == 2 ? 0x50b0000000070f00ull : 0x5c47000000470505ull; // LOP.AND R5, R5, R4
        code[13] = 0xeff07f8009c7ff05;  // AST 1.w, R5
        code[14] = 0xe30000000007000f;
        constexpr std::array<biwa::graphics::Rgba8, 3> expected{{
            {64, 64, 0, 0}, {96, 64, 0, 64}, {191, 64, 0, 255}}};
        if (!write_stage(vertex, vertex_header, code) || !Write(&memory, data, stages.data(), sizeof(stages)) ||
            !call("nvnProgramSetShaders", {program, 2, data}) || !run(257, true) ||
            !nvn.pixels() || nvn.pixels()->center != expected[variant]) {
            std::cerr << "PSET vertex output mismatch for variant " << variant << '\n';
            return false;
        }
        // Variant 1 writes alpha 0.25. Change the reference without
        // recompiling the guest program. Bit i means reference i passes.
        if (variant == 1) {
            constexpr std::array refs{0.f, 0.25f, 0.58f};
            constexpr std::array masks{0u, 4u, 2u, 6u, 1u, 5u, 3u, 7u};
            for (unsigned test = 1; test <= masks.size(); ++test) {
                alpha_compare = test;
                for (unsigned i = 0; i < refs.size(); ++i) {
                    reference = refs[i];
                    const auto pixel = (masks[test - 1] & (1u << i)) ? expected[1] :
                                       biwa::graphics::Rgba8{32, 0, 0, 255};
                    if (!run(257, true) || !nvn.pixels() || nvn.pixels()->center != pixel) {
                        std::cerr << "Alpha compare " << test << " failed at reference " << reference << '\n';
                        return false;
                    }
                }
            }
        }
    }
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code)) return false;
    // Sparse ALD location 7 replaces W with the raw bits from stream 1.
    // Base instance 1 selects W=1. The parent's second stream points at W=0
    // until CallCommands replaces it, leaving stream 0 intact.
    sparse = true;
    constexpr std::array<std::uint64_t, 8> sparse_code{
        0, 0xefd9ff800807ff00, 0xefd87f800f07ff03, 0xeff1ff800707ff00, 0, 0xe30000000007000f, 0, 0};
    constexpr std::array<float, 9> xy{-1, -1, 3, -1, -1, 3, 0, 1, 0};
    constexpr std::array<std::uint64_t, 4> buffers{vertices, 24, vertices + 28, 8};
    constexpr std::array<std::uint32_t, 4> streams{8, 0, 4, 1};
    std::array<std::uint32_t, 8> attrs{0x16};
    if (!write_stage(vertex, vertex_header, sparse_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !call("nvnProgramSetShaders", {program, 2, data}) ||
        !Write(&memory, vertices, xy.data(), sizeof(xy)) ||
        !Write(&memory, bindings, streams.data(), sizeof(streams)) ||
        !Write(&memory, ranges, buffers.data(), sizeof(buffers))) {
        return false;
    }
    for (auto format : {0x0bu, 0x0cu, 0x0au}) {  // R32UI, R32I, R32F with identical shader bytes.
        attrs[7] = 0x100 | format;
        if (!Write(&memory, inputs, attrs.data(), sizeof(attrs)) || !run(257, true) ||
            !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
            std::cerr << "Sparse instanced vertex input lost stream, numeric type or W\n";
            return false;
        }
    }
    // Forward all four ALD components through a varying. The secondary sets the
    // layout and the caller draws after CallCommands. Reuse identical shader bytes.
    constexpr std::array<std::uint64_t, 8> pass_attributes{
        0, 0xefd9ff800807ff00, 0xefd9ff801207ff04, 0xeff1ff800707ff00,
        0, 0xeff1ff800807ff04, 0xe30000000007000f, 0};
    constexpr std::array<std::uint64_t, 8> output_color{
        0, 0xe003ff880ff7ff00, 0xe003ff884ff7ff01, 0xe003ff888ff7ff02,
        0, 0xe003ff88cff7ff03, 0xe30000000007000f, 0};
    auto color_header = biwa::test::kSampledFragment.header;
    color_header[6] = 0xaa;
    if (!write_stage(vertex, vertex_header, pass_attributes) ||
        !write_stage(fragment, color_header, output_color) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !call("nvnProgramSetShaders", {program, 2, data})) return false;
    const auto before = nvn.defaulted_attributes();
    const auto draws_before = nvn.defaulted_draws();
    std::array<std::uint32_t, 11> layout{0x16};
    for (const auto [count, enabled] : {std::pair{10u, false}, {11u, true}, {11u, false}, {10u, false}}) {
        attrib_count = count;
        layout[10] = enabled ? 0x10a : 0;  // R32F on stream 1 supplies red = 1.
        const auto expected = enabled ? biwa::graphics::Rgba8{255, 0, 0, 255} : biwa::graphics::Rgba8{0, 0, 0, 255};
        if (!Write(&memory, inputs, layout.data(), sizeof(layout)) || !run(257, true) ||
            !nvn.pixels() || nvn.pixels()->center != expected) {
            std::cerr << "Disabled vertex default or cache mismatch at count " << count << '\n';
            return false;
        }
    }
    if (nvn.defaulted_attributes() != before + 3 || nvn.defaulted_draws() != draws_before + 3) return false;
    attrib_count = 8;
    if (!Write(&memory, inputs, attrs.data(), sizeof(attrs)) ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code)) return false;
    // The secondary supplies both the selector binding and its inline update.
    // Guest memory starts at 2 (disabled location 8). Value 1 keeps W=1,
    // value 3 sets W=0. Replaying 1 exercises both shader and pipeline caches.
    constexpr std::array<std::uint64_t, 16> variants{
        0, 0xefd9ff800807ff00, 0x4c9807b000070004, 0x3665038000170407,
        0, 0xe24000000400000f, 0x4c9807b000070004, 0x3665038000270407,
        0, 0xe24000000180000f, 0x010000000007f003, 0xe24000000107000f,
        0, 0xefd87f801007ff03, 0xeff1ff800707ff00, 0xe30000000007000f};
    constexpr std::uint32_t stale = 2;
    if (!write_stage(vertex, vertex_header, variants) ||
        !Write(&memory, vertices + 256, &stale, 4) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !call("nvnProgramSetShaders", {program, 2, data})) return false;
    for (auto value : {1u, 3u, 1u}) {
        permutation = value;
        if (!run(257, true) || !nvn.pixels() ||
            (nvn.pixels()->center == biwa::graphics::Rgba8{0, 255, 0, 255}) != (value == 1)) {
            std::cerr << "Stale draw selector or cached vertex permutation " << value << '\n';
            return false;
        }
    }
    permutation = 0;
    // InstanceIndex (including firstInstance) supplies W. Flip the sign
    // of the clip distance independently to reject the whole triangle.
    std::array<std::uint64_t, 12> builtin{
        0, 0xefd9ff800807ff00, 0xefd87f802f87ff04, 0x5cb8000000470a03,
        0, 0x0103f8000007f005, 0xeff07f802c07ff05, 0xeff1ff800707ff00,
        0, 0xe30000000007000f, 0, 0};
    for (bool clipped : {false, true}) {
        if (clipped) builtin[5] = 0x010bf8000007f005;
        if (!write_stage(vertex, vertex_header, builtin) ||
            !Write(&memory, data, stages.data(), sizeof(stages)) ||
            !call("nvnProgramSetShaders", {program, 2, data}) ||
            !run(257, true) || !nvn.pixels() ||
            (nvn.pixels()->center == biwa::graphics::Rgba8{0, 255, 0, 255}) == clipped) {
            std::cerr << "InstanceIndex or ClipDistance mismatch\n";
            return false;
        }
    }
    // Scale an indexed UBO word by four using both halves of XMAD, then
    // subtract 0x40000. Only the correct byte offset gives clip W = 1.
    constexpr std::array<std::uint64_t, 16> global_code{
        0, 0xefd9ff800807ff00, 0xef9400600207ff06, 0x36007f8000470607,
        0, 0x3620039000470606, 0x1c0fffc000070606, 0x4c10800004470604,
        0, 0x4c1008000457ff05, 0xeed4200000070403, 0xeff1ff800707ff00,
        0, 0xe30000000007000f, 0, 0};
    constexpr std::uint32_t offset = 0x10001;
    constexpr std::array<float, 8> storage{0, 1};
    storage_read = true;
    if (!write_stage(vertex, vertex_header, global_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !call("nvnProgramSetShaders", {program, 2, data}) ||
        !Write(&memory, vertices + 32, &offset, sizeof(offset)) ||
        !Write(&memory, storage_address, storage.data(), sizeof(storage)) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "Vertex LDG lost the indexed UBO offset or the inherited graphics SSBO\n";
        return false;
    }
    // The fragment stage aliases the vertex SSBO. Set bit (35 & 31) in
    // word two and verify that the original bits survive the atomic update.
    constexpr auto mask_code = std::to_array<std::uint64_t>({
        0, 0x4c98078014470008, 0x4c98078014570009, 0x010000000237f005,
        0, 0x010000000017f003, 0x5bfc01800057ff02, 0xebf9000083070802,
        0, 0x5c9807800ff70000, 0x0103f8000007f001, 0x5c9807800ff70002,
        0, 0x0103f8000007f003, 0xe30000000007000f, 0,
    });
    fragment_mask = true;
    std::array<std::uint32_t, 8> mask{0, 0x3f800000, 0x4000, 17, 18, 19, 20, 21};
    auto expected = mask;
    expected[2] |= 8;
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, mask_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) ||
        !call("nvnProgramSetShaders", {program, 2, data}) ||
        !Write(&memory, storage_address, mask.data(), sizeof(mask)) || !run(257, true) ||
        !Read(&memory, storage_address, mask.data(), sizeof(mask)) || mask != expected ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "Fragment SSBO mask or aliasing mismatch\n";
        return false;
    }
    // An untouched target inherits in either direction across CallCommands.
    inherit_targets = true;
    for (bool setup_only : {true, false}) {
        if (!run(257, setup_only, true) || !nvn.pixels() ||
            nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) return false;
    }
    // Explicitly unbind the caller's target. The fragment atomic must still
    // run, including for a program with no color or depth export registers.
    unbind_targets = true;
    auto storage_header = biwa::test::kSampledFragment.header;
    storage_header[18] = 0;
    if (!write_stage(fragment, storage_header, mask_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data})) return false;
    mask[2] = 0x4000;
    if (!Write(&memory, storage_address, mask.data(), sizeof(mask)) || !run(257, false, true) ||
        !Read(&memory, storage_address, mask.data(), sizeof(mask)) || mask != expected ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{32, 0, 0, 255} ||
        !stats.str().contains("zero-RT binding=explicit vs=") ||
        !stats.str().contains("instances=2 area=14x11 storage_barrier=yes")) {
        std::cerr << "Zero-target draw lost the fragment atomic or changed the caller's target\n";
        return false;
    }
    fragment_mask = unbind_targets = false;
    // ((0xffffffff + 1) >> 16) + 2 = 0x10002. LEA.HI adds 8 >> 1, SHR yields 0x4001.
    constexpr auto integer_code = std::to_array<std::uint64_t>({
        0, 0x010000000087f004, 0x010ffffffff7f005, 0x010000000017f006,
        // Preserve bit 3 through a LUT, reverse it, count leading zeros, then reconstruct 8.
        0, 0x3d8002ffffe70404, 0x3800010200070404, 0x5c30020000470004,
        0, 0x5bfc03000047ff04, 0x5c4702000ff70404, 0x5c4701000ff70404,
        0, 0x010000000027f003, 0x5cc001a000670503, 0x5bdf7f81f0370404,
        0, 0x3828000000270404, 0x365b138400170400, 0x3655138400170401,
        0, 0x3655138000170402, 0x0103f8000007f003, 0xe30000000007000f,
    });
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, integer_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "Fragment shifted integer sum mismatch\n";
        return false;
    }
    // The vertex shader still reads storage. No shader writes it this time.
    unbind_targets = true;
    if (!run(257, false, true) || !stats.str().contains("instances=2 area=14x11 storage_barrier=no") ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{32, 0, 0, 255}) return false;
    omit_viewport = true;
    if (!run(257, false, true) || !stats.str().contains("storage_barrier=no action=no-op") ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{32, 0, 0, 255}) return false;
    inherit_targets = unbind_targets = omit_viewport = false;
    // ISCADD uses the five-bit shift and a signed 20-bit addend. (2 << 6) +/- 16 yields 144 and 112.
    constexpr auto scaled_immediate = std::to_array<std::uint64_t>({
        0, 0x010000000027f004, 0x3818030001070405, 0x3918037fff070406,
        0, 0x3655138009070500, 0x3655138007070601, 0x5c1a010000570407, // 144 - (2 << 2)
        0, 0x3655138008870702, 0x0103f8000007f003, 0xe30000000007000f,
    });
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, scaled_immediate) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 255, 255, 255}) {
        std::cerr << "Signed immediate or negated ISCADD mismatch\n";
        return false;
    }
    constexpr auto byte_channels = std::to_array<std::uint64_t>({
        0, 0x010010001007f004, 0x5cb8000000470200, 0x5cb8020000470201,
        0, 0x5cb8040000470202, 0x5cb8060000470203, 0xe30000000007000f,
    });
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, byte_channels) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "Packed byte to float mismatch\n";
        return false;
    }
    // Truncating UINT_MAX to float and back gives 0xffffff00. The sign
    // test selects 1, so IADD3 gives -2. Both comparisons must produce full
    // masks for OR.NZ of their complements to leave P0 false.
    constexpr auto particles = std::to_array<std::uint64_t>({
        0, 0x010ffffffff7f004, 0x5cb8018000470a05, 0x5cb0118000570a05,
        0, 0x375513fff0070500, 0x364d02000017ff06, 0x5cc603000067ff07,
        0, 0x5cba000000772a08, 0x308403bf00070809, 0x365503800017060a,
        0, 0x5c40338000a709ff, 0x0103f8000007f001, 0x010000000000f001,
        0, 0x5ce0800000773aff, 0x50a0038000070d0f, 0x010000000007f002,
        0, 0x589403800ff10802, 0x3829000001f7070b, 0x1d00000000170b0b, // 1 - (-2 >> 31) == 2
        0, 0x3655138000270b03, 0xe30000000007000f, 0,
    });
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, particles) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 255, 255, 255}) {
        std::cerr << "Fragment particle conversion or predicate mismatch\n";
        return false;
    }
    // LUT 0xec computes (2 & 6) | 1 = 3. With P0 true, the first BRA.NEU
    // must skip the red overwrite and the second must fall through to green.
    constexpr auto flags = std::to_array<std::uint64_t>({
        0, 0x010000000027f004, 0x010000000067f005, 0x0103f8000007f003,
        0, 0x3cec028000170407, 0x3655138000370700, 0x3665038000370707,
        0, 0x58c283800ff7ffff, 0xe24000000080000d, 0x010000000007f000,
        0, 0x010000000007f001, 0x58c283800ff700ff, 0xe24000000100000d,
        0, 0x0103f8000007f001, 0x0983fc0000070002, 0xe30000000007000f,
    });
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, flags) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 255, 128, 255}) {
        std::cerr << "Fragment condition-code branch or negated immediate add mismatch\n";
        return false;
    }
    // FMUL.M2(.25, 1), FMUL.D4(1, 1), CEIL(.25), RCP(-(-1)).
    constexpr auto postprocess = std::to_array<std::uint64_t>({
        0, 0x0103e8000007f004, 0x0103f8000007f005, 0x010bf8000007f006,
        0, 0x5c681c0000570400, 0x5c68140000570501, 0x5ca8150000470a02,
        0, 0x5081000000470603, 0xe30000000007000f, 0,
    });
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, postprocess) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(257, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{128, 64, 255, 255}) {
        std::cerr << "Fragment scale, ceiling or negated reciprocal mismatch\n";
        return false;
    }
    constexpr auto shadow = kMemory + 0xe900, compare_sampler = kMemory + 0xea00;
    if (!write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kShadowCode) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !call("nvnTextureBuilderSetDefaults", {texture_builder}) ||
        !call("nvnTextureBuilderSetDevice", {texture_builder, kDevice}) ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, 48, 32}) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x35}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, shader_pool, 0x3000}) ||
        !call("nvnTextureInitialize", {shadow, texture_builder}) || !cpu.x[0] ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, shadow, 0}) ||
        !call("nvnSamplerBuilderSetMinMagFilter", {sampler_builder, 0, 0}) ||
        !call("nvnSamplerBuilderSetCompare", {sampler_builder, 1, 2}) ||
        !call("nvnSamplerInitialize", {compare_sampler, sampler_builder}) || !cpu.x[0] ||
        !call("nvnSamplerPoolRegisterSampler", {samplers, 256, compare_sampler}) ||
        !call("nvnCommandBufferBeginRecording", {kCommand}) ||
        !call("nvnCommandBufferSetRenderTargets", {kCommand, 0, 0, 0, shadow})) {
        return false;
    }
    const auto clear = Find(memory, context, lookup, "nvnCommandBufferClearDepthStencil");
    cpu = {};
    cpu.x[0] = kCommand;
    cpu.x[1] = 1;
    cpu.x[2] = 1;
    cpu.x[3] = 0xff;
    constexpr float depth_value = 0.5f;
    std::memcpy(cpu.v[0], &depth_value, sizeof(depth_value));
    if (!clear || clear(&cpu, &context) != BIWA_NSO_OK || !call("nvnCommandBufferEndRecording", {kCommand})) {
        return false;
    }
    const auto recorded = cpu.x[0];
    const auto before_depth = nvn.render_stats();
    active_depth = shadow;
    if (!Write(&memory, data + 0xc0, &recorded, sizeof(recorded)) ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data + 0xc0}) || !run(256, true) ||
        !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{0, 255, 0, 255}) {
        std::cerr << "Fragment shadow comparison mismatch\n";
        return false;
    }
    // Keep the shadow program and sampler live while installing the raw depth
    // reader. Both draws use identical filtering and addressing in one batch.
    if (!call("nvnProgramInitialize", {shadow_program, kDevice}) ||
        !call("nvnProgramSetShaders", {shadow_program, 2, data}) ||
        !call("nvnSamplerPoolRegisterSampler", {samplers, 257, compare_sampler})) return false;
    // Read the same cleared depth image as a regular sampler2D without a comparison.
    constexpr auto depth_sampler = kMemory + 0xeb00;
    if (!call("nvnSamplerBuilderSetCompare", {sampler_builder, 0, 2}) ||
        !call("nvnSamplerInitialize", {depth_sampler, sampler_builder}) || !cpu.x[0] ||
        !call("nvnSamplerPoolRegisterSampler", {samplers, 256, depth_sampler}) ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(256, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{128, 0, 0, 255}) {
        std::cerr << "Fragment depth read mismatch\n";
        return false;
    }
    shadow_first = true;
    if (!run(256, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{128, 0, 0, 255}) {
        std::cerr << "Raw sample incorrectly reused a comparison sampler in the same submission\n";
        return false;
    }
    shadow_first = false;
    if (!call("nvnProgramFinalize", {shadow_program})) return false;
    const auto after_depth = nvn.render_stats();
    // This vertex program reads a storage buffer, so retain the barrier.
    if (after_depth.merged_barriers != before_depth.merged_barriers ||
        after_depth.depth_reads <= before_depth.depth_reads || after_depth.depth_copies != before_depth.depth_copies) {
        std::cerr << "Read-only depth sampling should not copy the attachment\n";
        return false;
    }
    // The first draw samples a writable attachment. Only it requires a snapshot.
    mixed_depth = true;
    if (!run(256, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{128, 0, 0, 255} ||
        nvn.render_stats().depth_copies != after_depth.depth_copies + 1 ||
        nvn.render_stats().depth_reads != after_depth.depth_reads + 1) {
        std::cerr << "A depth writer should not force copies for subsequent readers\n";
        return false;
    }
    // The same D24S8 image can instead supply unsigned stencil values.
    // Convert the low byte to float so a depth sample would read zero.
    auto stencil_code = biwa::test::kSampledFragment.code;
    stencil_code[5] = 0x5cb8000000070200;  // I2F.U8 R0, R0
    stencil_code[6] = 0x0103f8000007f003;  // MOV32I R3, 1.0
    stencil_code[7] = 0xe30000000007000f;
    if (!call("nvnTextureViewSetDefaults", {view}) ||
        !call("nvnTextureViewSetDepthStencilMode", {view, 1}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, shadow, view}) ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, stencil_code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data}) ||
        !run(256, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 0, 0, 255} ||
        nvn.render_stats().depth_copies != after_depth.depth_copies + 2 ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, 256, shadow, 0}) ||
        !write_stage(fragment, biwa::test::kSampledFragment.header, biwa::test::kSampledFragment.code) ||
        !Write(&memory, data, stages.data(), sizeof(stages)) || !call("nvnProgramSetShaders", {program, 2, data})) {
        std::cerr << "Stencil sampling or writable attachment feedback mismatch\n";
        return false;
    }
    mixed_depth = false;
    active_depth = 0;
    if (!run(256, true) || !nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{128, 0, 0, 255} ||
        !call("nvnTextureFinalize", {shadow})) {
        std::cerr << "Depth did not survive attachment feedback\n";
        return false;
    }
    // A shader that ignores location 10 must still reject broken enabled bindings.
    const auto draw = Find(memory, context, lookup, "nvnCommandBufferDrawArrays");
    const auto reject = [&](std::uint32_t attribute, std::uint32_t divisor, std::string_view reason) {
        const std::array stream_state{4u, divisor};
        layout = {};
        layout[10] = attribute;
        if (!Write(&memory, inputs, layout.data(), sizeof(layout)) ||
            !Write(&memory, bindings, stream_state.data(), sizeof(stream_state)) ||
            !call("nvnCommandBufferBeginRecording", {kCommand}) ||
            !call("nvnCommandBufferSetRenderTargets", {kCommand, 1, data + 0xa0, 0, 0, 0}) ||
            !call("nvnCommandBufferBindProgram", {kCommand, program, 3}) ||
            !call("nvnCommandBufferBindVertexAttribState", {kCommand, 11, inputs}) ||
            !call("nvnCommandBufferBindVertexStreamState", {kCommand, 1, bindings})) return false;
        cpu = {};
        cpu.x[0] = kCommand;
        cpu.x[1] = 4;
        cpu.x[3] = 3;
        return draw && draw(&cpu, &context) == BIWA_NSO_HOST_CALLBACK_FAILED && nvn.failure() &&
               nvn.failure()->message().find(reason) != std::string::npos &&
               call("nvnCommandBufferEndRecording", {kCommand});
    };
    if (!reject(0x20a, 0, "vertex stream 2 needs") ||
        !reject(0x00a, 2, "divisor 2") ||
        !reject(0x0ff, 0, "unsupported vertex location 10 format 0xff") ||
        !reject(0x100a, 0, "stream 16")) return false;
    return call("nvnProgramFinalize", {program}) && call("nvnSamplerPoolFinalize", {samplers}) &&
           call("nvnMemoryPoolFinalize", {shader_pool});
}

bool TestCompute(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, NvnFrame& nvn) {
    if (!nvn.pixels()) {
        return true;  // The preceding tests already verified the ABI on a host without Vulkan.
    }
    constexpr auto input = kMemory + 0x7300, output = kMemory + 0x7400;
    constexpr auto descriptors = kMemory + 0x7500, command = kMemory + 0x7640;
    constexpr auto program = kMemory + 0x7800, shader_pool = kMemory + 0x7900, image_pool = kMemory + 0x7a00;
    constexpr auto pool_builder = kMemory + 0x1c0, texture_builder = kMemory + 0x200;
    constexpr auto view = kMemory + 0x3c0, data = kMemory + 0x500;
    constexpr auto control = kShaderStorage + 0x400;
    constexpr auto args = kShaderStorage + 0xd00;
    constexpr unsigned input_id = 256, output_id = 257;
    constexpr std::array source{0u, 0u, 0u, 8u, 2u, 1u};
    constexpr std::array destination{0u, 0u, 0u, 48u, 32u, 1u};
    constexpr std::array color{1.f, 0.f, 1.f, 1.f};
    constexpr std::uint32_t code_magic = 0x12345679;
    constexpr std::array stage{kShaderStorage, control};
    std::array<std::uint32_t, 0x880 / 4> header{};
    header[0] = 0x98761234;
    header[1] = 1;
    header[2] = 16;
    header[0x20 / 4] = sizeof(header);
    header[0x704 / 4] = 0x100 + sizeof(biwa::test::kComputeCode);
    std::ranges::copy(biwa::test::kComputeLayout.local_size, header.begin() + 0x748 / 4);
    header[0x754 / 4] = biwa::test::kComputeLayout.shared_bytes;

    BiwaCpu cpu{};
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> registers) {
        const auto address = Resolve(memory, context, lookup, name);
        const auto invoke = Slot(context, address);
        cpu = {};
        cpu.pc = address;
        std::ranges::copy(registers, cpu.x);
        const auto result = invoke ? invoke(&cpu, &context) : BIWA_NSO_MISSING_BLOCK;
        if (result != BIWA_NSO_OK) {
            std::cerr << "Compute test call failed at " << name << '\n';
        }
        return result == BIWA_NSO_OK;
    };
    if (!Write(&memory, kShaderStorage, &code_magic, sizeof(code_magic)) ||
        !Write(&memory, kShaderStorage + 0x100, biwa::test::kComputeCode.data(), sizeof(biwa::test::kComputeCode)) ||
        !Write(&memory, control, header.data(), sizeof(header)) || !Write(&memory, args, stage.data(), sizeof(stage)) ||
        !call("nvnMemoryPoolBuilderSetDefaults", {pool_builder}) ||
        !call("nvnMemoryPoolBuilderSetDevice", {pool_builder, kDevice}) ||
        !call("nvnMemoryPoolBuilderSetFlags", {pool_builder, 0x52}) ||
        !call("nvnMemoryPoolBuilderSetStorage", {pool_builder, kShaderStorage, 0x1000}) ||
        !call("nvnMemoryPoolInitialize", {shader_pool, pool_builder}) || cpu.x[0] != 1 ||
        !call("nvnMemoryPoolBuilderSetFlags", {pool_builder, 0x12}) ||
        !call("nvnMemoryPoolBuilderSetStorage", {pool_builder, kShaderStorage + 0x1000, 0x4000}) ||
        !call("nvnMemoryPoolInitialize", {image_pool, pool_builder}) || cpu.x[0] != 1 ||
        !call("nvnProgramInitialize", {program, kDevice}) || cpu.x[0] != 1 ||
        !call("nvnProgramSetShaders", {program, 1, args}) || cpu.x[0] != 1 ||
        !call("nvnTextureBuilderSetDefaults", {texture_builder}) ||
        !call("nvnTextureBuilderSetDevice", {texture_builder, kDevice}) ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, source[3], source[4]}) ||
        !call("nvnTextureBuilderSetFlags", {texture_builder, 4}) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x25}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, kPool, 0x3800}) ||
        !call("nvnTextureInitialize", {input, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x38}) ||
        !call("nvnTextureBuilderSetTarget", {texture_builder, 4}) ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, 2 * source[3], 2 * source[4]}) ||
        !call("nvnTextureBuilderSetDepth", {texture_builder, 2}) ||
        !call("nvnTextureBuilderSetLevels", {texture_builder, 2}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, image_pool, 0}) ||
        !call("nvnTextureInitialize", {output, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnTexturePoolInitialize", {descriptors, kPool, 0, output_id + 2}) || cpu.x[0] != 1 ||
        !call("nvnTexturePoolRegisterImage", {descriptors, input_id, input, 0}) ||
        !call("nvnTextureViewSetDefaults", {view}) || !call("nvnTextureViewSetFormat", {view, 0x25}) ||
        !call("nvnTextureViewSetTarget", {view, 1}) || !call("nvnTextureViewSetLayers", {view, 1, 1}) ||
        !call("nvnTextureViewSetLevels", {view, 1, 1}) ||
        !call("nvnTexturePoolRegisterImage", {descriptors, output_id, output, view}) ||
        !call("nvnCommandBufferInitialize", {command, kDevice}) || cpu.x[0] != 1) {
        return false;
    }
    if (!Write(&memory, data + 0x10, source.data(), sizeof(source)) ||
        !Write(&memory, data + 0x30, destination.data(), sizeof(destination)) ||
        !Write(&memory, data + 0x50, color.data(), sizeof(color)) ||
        !call("nvnCommandBufferBeginRecording", {command}) ||
        !call("nvnCommandBufferSetTexturePool", {command, descriptors}) ||
        !call("nvnCommandBufferClearTexture", {command, input, 0, data + 0x10, data + 0x50, 15}) ||
        !call("nvnCommandBufferBindProgram", {command, program, 0x20}) ||
        !call("nvnDeviceGetImageHandle", {kDevice, input_id}) || cpu.x[0] != input_id ||
        !call("nvnCommandBufferBindImage", {command, 5, 0, cpu.x[0]}) ||
        !call("nvnDeviceGetImageHandle", {kDevice, output_id}) || cpu.x[0] != output_id ||
        !call("nvnCommandBufferBindImage", {command, 5, 1, cpu.x[0]}) ||
        !call("nvnCommandBufferDispatchCompute", {command, 2, 1, 1}) ||
        !call("nvnCommandBufferBindImage", {command, 5, 0, output_id}) ||
        !call("nvnCommandBufferBindImage", {command, 5, 1, input_id}) ||
        !call("nvnCommandBufferDispatchCompute", {command, 2, 1, 1}) ||
        !call("nvnCommandBufferBarrier", {command, 0x10}) ||
        !call("nvnCommandBufferCopyTextureToTexture", {command, input, 0, data + 0x10,
                                                      kTexture, 0, data + 0x30, 0}) ||
        !call("nvnCommandBufferEndRecording", {command})) {
        return false;
    }
    const auto handle = cpu.x[0];
    // Overwrite the object's state and release the input before the GPU sees the recorded work.
    if (!call("nvnTexturePoolRegisterImage", {descriptors, input_id, output, view}) ||
        !call("nvnProgramFinalize", {program}) || !call("nvnTextureFinalize", {input}) ||
        !Write(&memory, data, &handle, sizeof(handle)) ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data}) || !call("nvnQueuePresentTexture", {kQueue, kWindow, 0})) {
        if (nvn.failure()) {
            std::cerr << *nvn.failure() << '\n';
        }
        return false;
    }
    if (!nvn.pixels() || nvn.pixels()->center != biwa::graphics::Rgba8{255, 0, 255, 255} ||
        nvn.pixels()->corner != biwa::graphics::Rgba8{255, 0, 255, 255}) {
        return false;
    }

    constexpr auto cube = kMemory + 0x7b00, sampler = kMemory + 0x7c00, sampler_pool = kMemory + 0x7d00;
    constexpr auto storage_pool = kMemory + 0x7e00, sampler_builder = kMemory + 0x280;
    constexpr auto texels = kMemory + 0x8200;
    constexpr std::uint64_t cube_offset = 0x1000;
    constexpr unsigned cube_id = 258, sampler_id = 256;
    constexpr unsigned cube_width = 4;
    header[0x704 / 4] = 0x100 + sizeof(biwa::test::kResourcesCode);
    std::ranges::copy(biwa::test::kResourcesLayout.local_size, header.begin() + 0x748 / 4);
    header[0x754 / 4] = biwa::test::kResourcesLayout.shared_bytes;
    if (!Write(&memory, kShaderStorage + 0x100, biwa::test::kResourcesCode.data(), sizeof(biwa::test::kResourcesCode)) ||
        !Write(&memory, control, header.data(), sizeof(header)) ||
        !call("nvnProgramInitialize", {program, kDevice}) || cpu.x[0] != 1 ||
        !call("nvnProgramSetShaders", {program, 1, args}) || cpu.x[0] != 1 ||
        !call("nvnMemoryPoolBuilderSetStorage", {pool_builder, kResourceStorage, 0x4000}) ||
        !call("nvnMemoryPoolInitialize", {storage_pool, pool_builder}) || cpu.x[0] != 1 ||
        !call("nvnTextureBuilderSetTarget", {texture_builder, 8}) ||
        !call("nvnTextureBuilderSetSize2D", {texture_builder, cube_width, cube_width}) ||
        !call("nvnTextureBuilderSetDepth", {texture_builder, 1}) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x25}) ||
        !call("nvnTextureBuilderSetStorage", {texture_builder, image_pool, cube_offset}) ||
        !call("nvnTextureBuilderGetStorageSize", {texture_builder}) || cpu.x[0] != 6 * 1024 ||
        !call("nvnTextureInitialize", {cube, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnSamplerBuilderSetDefaults", {sampler_builder}) ||
        !call("nvnSamplerBuilderSetDevice", {sampler_builder, kDevice}) ||
        !call("nvnSamplerBuilderSetMinMagFilter", {sampler_builder, 2, 0}) ||
        !call("nvnSamplerInitialize", {sampler, sampler_builder}) || cpu.x[0] != 1 ||
        !call("nvnSamplerPoolInitialize", {sampler_pool, storage_pool, 0x1000, sampler_id + 1}) || cpu.x[0] != 1 ||
        !call("nvnSamplerPoolRegisterSampler", {sampler_pool, sampler_id, sampler}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, cube_id, cube, 0})) {
        return false;
    }

    for (unsigned level = 0; level < 2; ++level) {
        const auto width = cube_width >> level;
        const std::array region{0u, 0u, 0u, width, width, 6u};
        std::array<biwa::graphics::Rgba8, 6 * cube_width * cube_width> colors{};
        const auto pixels = std::span(colors).first(6 * width * width);
        for (unsigned face = 0; face < 6; ++face) {
            const auto red = static_cast<std::uint8_t>(level == 1 && face == 0 ? 255 : face);
            std::ranges::fill(pixels.subspan(face * width * width, width * width),
                              biwa::graphics::Rgba8{red, 0, 0, 255});
        }
        if (!call("nvnTextureViewSetDefaults", {view}) ||
            !call("nvnTextureViewSetLevels", {view, level, 1}) ||
            !Write(&memory, data + 0x10, region.data(), sizeof(region)) ||
            !Write(&memory, texels, pixels.data(), pixels.size_bytes()) ||
            !call("nvnTextureWriteTexels", {cube, view, data + 0x10, texels}) ||
            !call("nvnTextureFlushTexels", {cube, view, data + 0x10})) {
            return false;
        }
        for (unsigned face = 0; face < 6; ++face) {
            const auto offset = kShaderStorage + 0x1000 + cube_offset + 1024 * face + 512 * level;
            biwa::graphics::Rgba8 pixel{};
            if (!Read(&memory, offset, &pixel, sizeof(pixel)) || pixel != pixels[face * width * width]) {
                std::cerr << "Cube face stride or mip offset is incorrect\n";
                return false;
            }
        }
    }

    // Neither pool is installed in the secondary buffer. Resolve its texture
    // handle against the caller, even after the secondary handle is finalized.
    constexpr auto child = kMemory + 0x8000;
    constexpr float initial = 10.f;
    constexpr std::uint32_t sentinel = 0x12345678;
    if (!Write(&memory, kResourceStorage + 32, &initial, sizeof(initial)) ||
        !Write(&memory, kResourceStorage + 64, &sentinel, sizeof(sentinel)) ||
        !call("nvnCommandBufferBeginRecording", {command}) ||
        !call("nvnCommandBufferSetTexturePool", {command, descriptors}) ||
        !call("nvnCommandBufferSetSamplerPool", {command, sampler_pool}) ||
        !call("nvnCommandBufferInitialize", {child, kDevice}) ||
        !call("nvnCommandBufferBeginRecording", {child}) ||
        !call("nvnCommandBufferBindProgram", {child, program, 0x20}) ||
        !call("nvnDeviceGetTextureHandle", {kDevice, cube_id, sampler_id}) ||
        !call("nvnCommandBufferBindTexture", {child, 5, 0, cpu.x[0]}) ||
        !call("nvnCommandBufferBindStorageBuffer", {child, 5, 0, kResourceStorage, 64}) ||
        !call("nvnCommandBufferBindStorageBuffer", {command, 5, 1, kResourceStorage + 32, 32}) ||
        !call("nvnCommandBufferDispatchCompute", {child, 1, 1, 1}) ||
        !call("nvnCommandBufferDispatchCompute", {child, 1, 1, 1}) ||
        !call("nvnCommandBufferEndRecording", {child})) {
        return false;
    }
    const auto child_handle = cpu.x[0];
    if (!Write(&memory, data, &child_handle, sizeof(child_handle)) ||
        !call("nvnCommandBufferCallCommands", {command, 1, data}) ||
        !call("nvnDeviceFinalizeCommandHandle", {kDevice, child_handle}) ||
        !call("nvnCommandBufferEndRecording", {command})) {
        return false;
    }
    const auto resource_handle = cpu.x[0];
    if (!Write(&memory, data, &resource_handle, sizeof(resource_handle)) ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data}) || !call("nvnQueueFinish", {kQueue})) {
        if (nvn.failure()) {
            std::cerr << *nvn.failure() << '\n';
        }
        return false;
    }
    float actual{};
    std::uint32_t untouched{};
    if (!Read(&memory, kResourceStorage + 32, &actual, sizeof(actual)) || actual != 12.f ||
        !Read(&memory, kResourceStorage + 64, &untouched, sizeof(untouched)) || untouched != sentinel) {
        std::cerr << "Expected two aliasing dispatches to accumulate into the bound word, got " << actual << '\n';
        return false;
    }

    // Keep the binding 32-byte aligned with one guard word on either side.
    auto reduction = header;
    reduction[0x704 / 4] = 0x100 + sizeof(biwa::test::kReductionCode);
    reduction[0x748 / 4] = 4;
    reduction[0x74c / 4] = 2;
    constexpr auto address = kResourceStorage + 0x400;
    static_assert(address % 32 == 0);
    std::array<std::int32_t, 4> extrema{73, 100, -100, 91};
    if (!Write(&memory, kShaderStorage + 0x100, biwa::test::kReductionCode.data(), sizeof(biwa::test::kReductionCode)) ||
        !Write(&memory, control, reduction.data(), sizeof(reduction)) ||
        !call("nvnProgramSetShaders", {program, 1, args}) || !cpu.x[0] ||
        !Write(&memory, address - 4, extrema.data(), sizeof(extrema)) ||
        !call("nvnCommandBufferBeginRecording", {command}) ||
        !call("nvnCommandBufferBindProgram", {command, program, 0x20}) ||
        !call("nvnCommandBufferBindStorageBuffer", {command, 5, 1, address, 8}) ||
        !call("nvnCommandBufferDispatchCompute", {command, 1, 1, 1}) ||
        !call("nvnCommandBufferEndRecording", {command}) ||
        !Write(&memory, data, &cpu.x[0], sizeof(cpu.x[0])) ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data}) ||
        !Read(&memory, address - 4, extrema.data(), sizeof(extrema)) ||
        extrema != std::array<std::int32_t, 4>{73, -2, 1, 91}) {
        if (nvn.failure()) std::cerr << *nvn.failure() << '\n';
        std::cerr << "Signed storage reduction or bounds mismatch\n";
        return false;
    }
    if (!Write(&memory, kShaderStorage + 0x100, biwa::test::kResourcesCode.data(), sizeof(biwa::test::kResourcesCode)) ||
        !Write(&memory, control, header.data(), sizeof(header)) ||
        !call("nvnProgramSetShaders", {program, 1, args}) || !cpu.x[0] ||
        !Write(&memory, data, &resource_handle, sizeof(resource_handle))) return false;

    // Replay with a packaged BC1 sRGB array viewed as a cube. Only +X at
    // mip 1 has half-intensity sRGB red (about 0.23 after decoding).
    constexpr auto array_texture = kMemory + 0x8500;
    constexpr std::uint64_t layout = 0x1000700000000;
    std::array<std::byte, 6 * 1024> blocks{};
    constexpr std::uint64_t red = 0x80008000;
    std::memcpy(blocks.data() + 512, &red, sizeof(red));
    if (!Write(&memory, kShaderStorage + 0x1000 + cube_offset, blocks.data(), blocks.size()) ||
        !Write(&memory, data + 0x40, &layout, sizeof(layout)) ||
        !call("nvnTextureBuilderSetTarget", {texture_builder, 4}) ||
        !call("nvnTextureBuilderSetDepth", {texture_builder, 6}) ||
        !call("nvnTextureBuilderSetFormat", {texture_builder, 0x46}) ||
        !call("nvnTextureBuilderSetPackagedTextureLayout", {texture_builder, data + 0x40}) ||
        !call("nvnTextureBuilderGetStorageSize", {texture_builder}) || cpu.x[0] != blocks.size() ||
        !call("nvnTextureInitialize", {array_texture, texture_builder}) || cpu.x[0] != 1 ||
        !call("nvnTextureViewSetDefaults", {view}) || !call("nvnTextureViewSetTarget", {view, 8}) ||
        !call("nvnTextureViewSetLayers", {view, 0, 6}) ||
        !call("nvnTexturePoolRegisterTexture", {descriptors, cube_id, array_texture, view}) ||
        !Write(&memory, kResourceStorage + 32, &initial, sizeof(initial)) ||
        !call("nvnQueueSubmitCommands", {kQueue, 1, data}) || !call("nvnQueueFinish", {kQueue}) ||
        !Read(&memory, kResourceStorage + 32, &actual, sizeof(actual)) || !(actual > 10.44f && actual < 10.49f)) {
        std::cerr << "Expected two linearized BC1 samples, got " << actual << '\n';
        return false;
    }

    const auto before_optional = actual;

    // A port may supply a neutral value for an intentionally omitted cube. An
    // explicit bad handle must still fail, even when the port opts in.
    nvn.SetOptionalComputeCube([](const biwa::Sha256Digest&, unsigned slot,
                                  std::span<const biwa::graphics::MaxwellUniformWord> words,
                                  std::span<const std::uint32_t>) { return slot == 0 && words.empty(); });
    enum class StorageAction { kSet, kInherit, kClear };
    const auto record = [&](bool invalid_handle, StorageAction storage = StorageAction::kSet) {
        return call("nvnCommandBufferBeginRecording", {command}) &&
            call("nvnCommandBufferBindProgram", {command, program, 0x20}) &&
            (!invalid_handle || call("nvnCommandBufferBindTexture", {command, 5, 0, 0x100000ff})) &&
            call("nvnCommandBufferBindStorageBuffer", {command, 5, 0, kResourceStorage, 64}) &&
            (storage == StorageAction::kInherit ||
             call("nvnCommandBufferBindStorageBuffer", {command, 5, 1, kResourceStorage + 32,
                                                         storage == StorageAction::kClear ? 0u : 32u})) &&
            call("nvnCommandBufferDispatchCompute", {command, 1, 1, 1}) &&
            call("nvnCommandBufferEndRecording", {command}) &&
            Write(&memory, data, &cpu.x[0], sizeof(cpu.x[0]));
    };
    if (!record(false) || !call("nvnQueueSubmitCommands", {kQueue, 1, data}) ||
        !Read(&memory, kResourceStorage + 32, &actual, sizeof(actual)) || actual != before_optional || !record(true)) {
        std::cerr << "Optional cube must sample zero for an omitted descriptor\n";
        return false;
    }
    const auto rejected = [&](std::string_view reason) {
        cpu = {};
        cpu.pc = Resolve(memory, context, lookup, "nvnQueueSubmitCommands");
        const auto submit = Slot(context, cpu.pc);
        cpu.x[0] = kQueue;
        cpu.x[1] = 1;
        cpu.x[2] = data;
        return submit && submit(&cpu, &context) == BIWA_NSO_HOST_CALLBACK_FAILED && nvn.failure() &&
               nvn.failure()->message().find(reason) != std::string::npos;
    };
    if (!rejected("unsupported texture/sampler handle")) return false;
    // Omitting a binding preserves the last successful submission. Explicitly
    // clearing it must still reject an access to that slot.
    if (!record(false, StorageAction::kInherit) || !call("nvnQueueSubmitCommands", {kQueue, 1, data}) ||
        !record(false, StorageAction::kClear) || !rejected("compute SSBO slot 1 is unbound")) return false;

    // A COS with no matching RRO must fail with the code fingerprint, launch layout and PC.
    constexpr std::array<std::uint64_t, 4> invalid{0, 0x508000000007ff02, 0xe30000000007000f, 0};
    header[0x704 / 4] = 0x100 + sizeof(invalid);
    return Write(&memory, kShaderStorage + 0x100, invalid.data(), sizeof(invalid)) &&
           Write(&memory, control, header.data(), sizeof(header)) &&
           call("nvnProgramSetShaders", {program, 1, args}) && cpu.x[0] && record(false) &&
           rejected("compute code 0x20 bytes, SHA-256 7ca8845b84219cc6, local 1x1x1, shared 0 bytes)") &&
           nvn.failure()->message().find("unmatched range reduction at +0x8") != std::string::npos;
}

}  // namespace

bool TestPlayer() {
    using namespace biwa::graphics;
    static_assert(FitDisplay(0, 720) == DisplayRect{} && FitDisplay(1280, 0) == DisplayRect{});
    static_assert(FitDisplay(1920, 1080) == DisplayRect{0, 0, 1920, 1080});
    static_assert(FitDisplay(2560, 1080) == DisplayRect{320, 0, 1920, 1080});
    static_assert(FitDisplay(1024, 768) == DisplayRect{0, 96, 1024, 576});
    constexpr PlayerInput gamepad{0x1010, 31, 30, {-32768, 0, 8689, 32767}};
    const auto down = [](int key) { return key == 'K' || key == 'W' || key == 37; };
    const auto pad = MapPlayerInput(true, gamepad, down);
    const auto idle = MapPlayerInput(false, gamepad, down);
    if (pad.buttons != 0x231503 || pad.sticks[0] != -32767 || pad.sticks[1] != 32767 ||
        pad.sticks[2] != 0 || pad.sticks[3] != 32767 || idle.buttons || idle.sticks[0] || idle.sticks[1]) return false;
    const auto quiet = [](int) { return false; };
    const auto dead = MapPlayerInput(true, {0, 30, 30, {-7849, 7849, 8689, -8689}}, quiet);
    const auto full = MapPlayerInput(true, {0, 0, 31, {32767, -32768, 32767, -32768}}, quiet);
    if (dead.buttons || std::ranges::any_of(dead.sticks, [](int value) { return value != 0; }) ||
        !(full.buttons & (1u << 9)) || full.sticks[0] != 32767 || full.sticks[1] != -32767 ||
        full.sticks[2] != 32767 || full.sticks[3] != -32767) return false;
    std::istringstream controls("A Space # override K\nLeft None\nLUp VK38\nLeftDeadzone 0\nRightDeadzone 32766\n");
    const auto config = ReadInputConfig(controls);
    if (!config) return false;
    const auto remapped = MapPlayerInput(true, {0, 0, 0, {123, 0, -32767, 32766}},
                                         [](int key) { return key == 32 || key == 38; }, *config);
    if (!(remapped.buttons & 1) || remapped.sticks[0] != 123 || remapped.sticks[1] != 32767 ||
        remapped.sticks[2] != -32767 || remapped.sticks[3] || MapPlayerInput(true, {}, down, *config).buttons) return false;
    for (const auto text : {"", "Z Space", "A VK256", "A VK0", "B A\nB B", "X 1 2", "RUp",
                            "RightDeadzone -1", "LeftDeadzone 32767", "LeftDeadzone 20x"}) {
        std::istringstream invalid(text);
        if (ReadInputConfig(invalid)) return false;
    }
    std::array<float, 100> intervals{};
    intervals.fill(16);
    intervals[0] = 1000;
    intervals[55] = 20;
    if (FrameP99({}) != 0 || FrameP99(intervals) != 20 ||
        FrameP99(std::span(intervals).first(99)) != 1000) return false;
    FramePacer pacer;
    constexpr auto period = biwa::runtime::kVsyncPeriod;
    const FramePacer::Time t{period};
    return pacer.Schedule(t) == t && pacer.Schedule(t) == t + period &&
           pacer.Schedule(t + period * 10) == t + period * 10 &&
           pacer.Schedule(t + period * 10) == t + period * 11 &&
           pacer.Schedule(t + period * 11, 2) == t + period * 11 &&
           pacer.Schedule(t + period * 11, 2) == t + period * 13 &&
           pacer.Schedule(t + period * 13, 0) == t + period * 13 &&
           pacer.Schedule(t + period * 13, 0) == t + period * 13 &&
           pacer.Schedule(t + period * 13, 1) == t + period * 13 &&
           pacer.Schedule(t + period * 13, 1) == t + period * 14;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--vp9-ivf") return biwa::test::HashVp9Stream(argv[2]);
    if (!TestPlayer()) {
        std::cerr << "Window input or frame pacing mismatch\n";
        return 1;
    }
    GuestMemory memory;
    if (!memory.Map(kMemory, 0xd000, GuestAccess::kRead | GuestAccess::kWrite) ||
        !memory.Map(kMemory + 0xe000, 0x1000, GuestAccess::kRead | GuestAccess::kWrite) ||
        !memory.Map(kSecondStorage, kSecondSize, GuestAccess::kRead | GuestAccess::kWrite) ||
        !memory.Map(kReadOnly, 0x4000, GuestAccess::kRead) ||
        !memory.Map(kShaderStorage, 0x5000, GuestAccess::kRead | GuestAccess::kWrite) ||
        !memory.Map(kResourceStorage, 0x6000, GuestAccess::kRead | GuestAccess::kWrite)) {
        return 1;
    }
    NvnFrame nvn(biwa::graphics::FrameMode::kOffscreen, biwa::graphics::FramePipeline::kPositionColor);
    const auto slots = NvnFrame::Thunks();
    BiwaNsoContext context{
        .state = &memory, .read = Read, .write = Write, .port_data = &nvn, .thunk_base = kSlots,
        .thunks = slots.data(), .thunk_count = slots.size(), .probe = Probe,
        .read_counter = [](void*) -> std::uint64_t { return 19200; },
    };

    if (argc == 2 && std::string_view(argv[1]) == "--vp9-only")
        return TestNvdecPlane() && TestVp9Keyframe(context) ? 0 : 1;
    if (!TestNvdecPlane() || !TestVp9Keyframe(context) || !TestHost1xInspection() ||
        !TestNvMap(memory, context) || !TestMediaChannels(memory, context)) {
        std::cerr << "NvMap driver lifecycle or guest memory validation failed\n";
        return 1;
    }
    BiwaCpu cpu{};
    cpu.x[0] = kMemory - 1;
    if (NvnFrame::Bootstrap(&cpu, &context) != BIWA_NSO_MEMORY_FAULT || context.fault_address != kMemory - 1) {
        std::cerr << "Bootstrap should report an unmapped name\n";
        return 1;
    }
    constexpr char bootstrap[] = "nvnDeviceGetProcAddress";
    if (!Write(&memory, kMemory, bootstrap, sizeof(bootstrap))) {
        return 1;
    }
    cpu.x[0] = kMemory;
    if (NvnFrame::Bootstrap(&cpu, &context) != BIWA_NSO_OK || cpu.x[0] != kSlots) {
        std::cerr << "Bootstrap should return a guest procedure slot\n";
        return 1;
    }
    const auto lookup = Slot(context, cpu.x[0]);
    if (!lookup || !InitializeObjects(memory, context, lookup, nvn)) {
        return 1;
    }
    const auto acquire = Find(memory, context, lookup, "nvnQueueAcquireTexture");
    const auto submit = Find(memory, context, lookup, "nvnQueueSubmitCommands");
    const auto present = Find(memory, context, lookup, "nvnQueuePresentTexture");
    if (!acquire || !submit || !present) {
        std::cerr << "NVN procedures should resolve by name\n";
        return 1;
    }

    cpu.x[0] = kQueue;
    cpu.x[1] = kWindow;
    cpu.x[2] = kMemory - 4;
    if (acquire(&cpu, &context) != BIWA_NSO_MEMORY_FAULT || context.fault_address != kMemory - 4) {
        std::cerr << "Acquire should validate the guest index destination before changing state\n";
        return 1;
    }
    constexpr std::uint64_t index = kMemory + 0x200;
    std::int32_t value = -1;
    cpu.x[2] = index;
    if (!Write(&memory, index, &value, sizeof(value)) || acquire(&cpu, &context) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        !Read(&memory, index, &value, sizeof(value)) || value != 0) {
        std::cerr << "A valid destination should acquire texture zero after a failed acquire\n";
        return 1;
    }
    cpu.x[0] = kQueue;
    if (acquire(&cpu, &context) != BIWA_NSO_OK || cpu.x[0] != 1) {
        std::cerr << "A texture already acquired should report a busy result\n";
        return 1;
    }
    cpu.x[0] = kQueue;
    cpu.x[1] = 1;
    cpu.x[2] = kMemory - 8;
    if (submit(&cpu, &context) != BIWA_NSO_MEMORY_FAULT || context.fault_address != kMemory - 8) {
        std::cerr << "Submission should check guest command handle addresses\n";
        return 1;
    }
    cpu.x[0] = kQueue;
    cpu.x[1] = kWindow;
    cpu.x[2] = 0;
    if (present(&cpu, &context) != BIWA_NSO_HOST_CALLBACK_FAILED || !nvn.failure() ||
        !nvn.failure()->message().starts_with("nvnQueuePresentTexture") || nvn.frames() != 0) {
        std::cerr << "Failed submission should leave the texture unsubmitted\n";
        return 1;
    }
    std::ostringstream stats;
    return TestMultipleResources(memory, context, lookup, nvn) &&
           TestSampledGraphics(memory, context, lookup, nvn, stats) &&
           TestCompute(memory, context, lookup, nvn) &&
           TestPresentation() && TestDisplayBlit() && TestComputeVolumeAndStorage() && TestComputeDepth() && TestHdrBlit() && (argc < 2 || (TestFrameDump(argv[1]) && TestCache(argv[1]))) &&
           TestUnimplementedCalls(memory, context, lookup, nvn) ? 0 : 1;
}
