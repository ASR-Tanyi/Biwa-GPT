// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/nvn.h"
#include "biwa/runtime/mem_access.h"

#include <algorithm>
#include <bit>
#include <format>
#include <new>

namespace biwa::graphics {
namespace {

constexpr std::uint32_t kCreate = 0xc0080101;
constexpr std::uint32_t kAlloc = 0xc0200104;
constexpr std::uint32_t kFree = 0xc0180105;
constexpr std::uint32_t kGetId = 0xc008010e;
constexpr std::uint32_t kPage = 4096;

BiwaNsoResult Fault(BiwaNsoContext& context, std::uint64_t address) {
    context.fault_address = address;
    return BIWA_NSO_MEMORY_FAULT;
}

}  // namespace

// The NVN port replaces SDK driver initialization. Media threads also call
// these lower-level entry points directly, outside the NVN procedure table.
BiwaNsoResult NvnFrame::Driver(BiwaCpu* cpu, BiwaNsoContext* context, DriverCall call) {
    auto* self = static_cast<NvnFrame*>(context->port_data);
    if (!self) return BIWA_NSO_HOST_CALLBACK_FAILED;
    const std::lock_guard lock(self->mutex_);
    const char* name = call == DriverCall::kOpen ? "NvOsDrvOpen" :
                       call == DriverCall::kClose ? "NvOsDrvClose" : "NvOsDrvIoctl";
    auto result = BIWA_NSO_HOST_CALLBACK_FAILED;
    try {
        result = self->NvMapCall(*cpu, *context, call, name);
    } catch (const std::bad_alloc&) {
        self->failure_.emplace(Errc::kIo, "NvMap allocation failed");
    }
    if (context->trace_nvn && (result != BIWA_NSO_OK || context->trace_nvn_calls)) {
        self->TraceCall(*cpu, *context, name, result);
    }
    return result;
}

BiwaNsoResult NvnFrame::NvMapCall(BiwaCpu& cpu, BiwaNsoContext& context, DriverCall call, const char* name) {
    if (call == DriverCall::kOpen) {
        std::array<char, 64> path{};
        for (std::size_t i = 0; i < path.size(); ++i) {
            if (cpu.x[0] > UINT64_MAX - i || !biwa_checked_read(&context, cpu.x[0] + i, &path[i], 1)) {
                return Fault(context, cpu.x[0]);
            }
            if (!path[i]) {
                const std::string_view device(path.data(), i);
                if (device != "/dev/nvmap") return Stop(name, std::format("unsupported device {}", device));
                if (nvmap_fd_) return Stop(name, "multiple concurrent NvMap descriptors");
                nvmap_fd_ = next_nvmap_fd_++;
                cpu.x[0] = nvmap_fd_;
                return BIWA_NSO_OK;
            }
        }
        return Stop(name, "unterminated device path");
    }
    if (!nvmap_fd_ || static_cast<std::uint32_t>(cpu.x[0]) != nvmap_fd_) {
        return Stop(name, "unknown NvMap descriptor");
    }
    if (call == DriverCall::kClose) {
        nvmap_objects_.clear();
        nvmap_fd_ = 0;
        cpu.x[0] = 0;
        return BIWA_NSO_OK;
    }

    const auto request = static_cast<std::uint32_t>(cpu.x[1]);
    if (request != kCreate && request != kAlloc && request != kFree && request != kGetId) {
        return Stop(name, std::format("unsupported /dev/nvmap request {:#x}", request));
    }
    // The SDK derives the in/out byte count from the ioctl encoding.
    const auto size = (request >> 16) & 0x3fff;
    const auto arg = cpu.x[2];
    std::array<std::uint32_t, 8> words{};
    if (!context.probe || !context.probe(context.state, arg, size, true) ||
        !biwa_checked_read(&context, arg, words.data(), size)) return Fault(context, arg);
    const auto reply = [&] { return biwa_checked_write(&context, arg, words.data(), size); };
    if (request == kCreate) {
        if (!words[0] || words[0] > UINT32_MAX - (kPage - 1) || next_nvmap_handle_ == 0) {
            return Stop(name, "invalid NvMap size or exhausted handles");
        }
        words[1] = next_nvmap_handle_++;
        nvmap_objects_.emplace(words[1], NvMapObject{(words[0] + kPage - 1) & ~(kPage - 1)});
        if (!reply()) {
            nvmap_objects_.erase(words[1]);
            return Fault(context, arg);
        }
    } else {
        const auto handle = request == kGetId ? words[1] : words[0];
        const auto found = nvmap_objects_.find(handle);
        if (found == nvmap_objects_.end()) return Stop(name, std::format("unknown NvMap handle {:#x}", handle));
        auto& object = found->second;
        if (request == kAlloc) {
            // Guest memory stays owned by the SDK. Store only its guest address.
            const auto address = (std::uint64_t{words[7]} << 32) | words[6];
            const auto align = std::max(words[3], kPage);
            if (object.address || !address || (words[2] & ~1u) || !std::has_single_bit(align) || address % align) {
                return Stop(name, std::format("unsupported NvMap allocation size {:#x}, flags {:#x}, alignment {:#x}, "
                                              "address {:#x}", object.size, words[2], words[3], address));
            }
            if (!context.probe(context.state, address, object.size, false) ||
                !context.probe(context.state, address, object.size, true)) return Fault(context, address);
            object.address = address;
        } else if (request == kGetId) {
            // This single-client device has one ID namespace per launch.
            words[0] = handle;
            if (!reply()) return Fault(context, arg);
        } else {
            words[2] = static_cast<std::uint32_t>(object.address);
            words[3] = static_cast<std::uint32_t>(object.address >> 32);
            words[4] = object.size;
            words[5] = 0;
            if (!reply()) return Fault(context, arg);
            nvmap_objects_.erase(found);
        }
    }
    cpu.x[0] = 0;
    return BIWA_NSO_OK;
}

}  // namespace biwa::graphics
