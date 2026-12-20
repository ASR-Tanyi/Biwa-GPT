// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/nvn.h"
#include "biwa/runtime/mem_access.h"

#include <algorithm>
#include <bit>
#include <format>
#include <new>

namespace biwa::graphics {
namespace {

constexpr std::uint32_t kGetSyncpoint = 0xc0080002;
constexpr std::uint32_t kReadSyncpoint = 0xc0080014;
constexpr std::uint32_t kSetSubmitTimeout = 0x40040007;
constexpr std::uint32_t kSetNvMapFd = 0x40044801;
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
        result = self->DriverRequest(*cpu, *context, call, name);
    } catch (const std::bad_alloc&) {
        self->failure_.emplace(Errc::kIo, "driver allocation failed");
    }
    if (context->trace_nvn && (result != BIWA_NSO_OK || context->trace_nvn_calls)) {
        self->TraceCall(*cpu, *context, name, result);
    }
    return result;
}

BiwaNsoResult NvnFrame::DriverRequest(BiwaCpu& cpu, BiwaNsoContext& context, DriverCall call, const char* name) {
    static constexpr std::array<std::string_view, 4> paths{
        "/dev/nvmap", "/dev/nvhost-ctrl", "/dev/nvhost-nvdec", "/dev/nvhost-vic"};
    if (call == DriverCall::kOpen) {
        std::array<char, 64> path{};
        for (std::size_t i = 0; i < path.size(); ++i) {
            if (cpu.x[0] > UINT64_MAX - i || !biwa_checked_read(&context, cpu.x[0] + i, &path[i], 1)) {
                return Fault(context, cpu.x[0]);
            }
            if (path[i]) continue;
            const std::string_view device(path.data(), i);
            const auto found = std::ranges::find(paths, device);
            if (found == paths.end()) return Stop(name, std::format("unsupported device {}", device));
            const auto kind = static_cast<DriverDevice>(found - paths.begin());
            if (kind == DriverDevice::kNvMap && nvmap_fd_) return Stop(name, "multiple concurrent NvMap descriptors");
            if (next_driver_fd_ > INT32_MAX) return Stop(name, "driver descriptors exhausted");
            const auto fd = next_driver_fd_++;
            driver_files_.emplace(fd, DriverFile{kind});
            if (kind == DriverDevice::kNvMap) nvmap_fd_ = fd;
            cpu.x[0] = fd;
            return BIWA_NSO_OK;
        }
        return Stop(name, "unterminated device path");
    }
    const auto fd = static_cast<std::uint32_t>(cpu.x[0]);
    const auto file = driver_files_.find(fd);
    if (file == driver_files_.end()) return Stop(name, std::format("unknown driver descriptor {}", fd));
    auto& channel = file->second;
    if (call == DriverCall::kClose) {
        if (fd == nvmap_fd_) {
            nvmap_objects_.clear();
            nvmap_fd_ = 0;
            for (auto& entry : driver_files_) entry.second.bound_nvmap = 0;
        }
        driver_files_.erase(file);
        cpu.x[0] = 0;
        return BIWA_NSO_OK;
    }

    const auto request = static_cast<std::uint32_t>(cpu.x[1]);
    if (channel.device != DriverDevice::kNvMap) {
        const auto path = paths[static_cast<std::size_t>(channel.device)];
        const bool control = channel.device == DriverDevice::kControl;
        const auto size = static_cast<std::uint32_t>(cpu.x[3]);
        const auto arg = cpu.x[2];
        if ((!control && request == kGetSyncpoint) || (control && request == kReadSyncpoint)) {
            std::array<std::uint32_t, 2> values{};
            if (size != sizeof(values)) return Stop(name, "invalid syncpoint query size");
            if (!context.probe || !context.probe(context.state, arg, size, true) ||
                !biwa_checked_read(&context, arg, values.data(), size)) return Fault(context, arg);
            if (control) {
                const auto owner = std::ranges::find_if(driver_files_, [&](const auto& item) {
                    return item.second.syncpoint_id == values[0];
                });
                if (!values[0] || owner == driver_files_.end()) return Stop(name, "unknown nvhost syncpoint");
                // Until a submission is supported the channel remains idle.
                values[1] = owner->second.syncpoint_value;
            } else {
                if (!channel.bound_nvmap || values[0] != 0) return Stop(name, "invalid media syncpoint query");
                // One completion counter per media channel. Reserve zero and
                // keep guest IDs within the Tegra X1 host1x syncpoint space.
                auto id = channel.syncpoint_id;
                if (!id) {
                    for (id = 1; id < 192; ++id) {
                        if (std::ranges::none_of(driver_files_, [id](const auto& item) {
                                return item.second.syncpoint_id == id;
                            })) break;
                    }
                    if (id == 192) return Stop(name, "nvhost syncpoints exhausted");
                }
                values[1] = id;
            }
            if (!biwa_checked_write(&context, arg, values.data(), size)) return Fault(context, arg);
            if (!control) channel.syncpoint_id = values[1];
        } else if (!control && (request == kSetNvMapFd || request == kSetSubmitTimeout)) {
            std::uint32_t value = 0;
            if (size != sizeof(value)) return Stop(name, "invalid media channel argument size");
            if (!biwa_checked_read(&context, arg, &value, size)) return Fault(context, arg);
            if (request == kSetSubmitTimeout) {
                if (!channel.bound_nvmap) return Stop(name, "unbound media channel");
                channel.submit_timeout_ms = value;
            } else {
                if (!value || value != nvmap_fd_) return Stop(name, std::format("invalid {} NvMap descriptor {}", path, value));
                if (channel.bound_nvmap) return Stop(name, std::format("{} already bound to NvMap", path));
                channel.bound_nvmap = value;
            }
        } else {
            return Stop(name, std::format("unsupported {} request {:#x}", path, request));
        }
        cpu.x[0] = 0;
        return BIWA_NSO_OK;
    }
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
