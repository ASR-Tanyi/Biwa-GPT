// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/nvn.h"
#include "biwa/runtime/mem_access.h"
#include "host1x.h"
#include "vp9.h"
#include "block_linear.h"
#include "biwa/core/hex.h"
#include "biwa/core/sha256.h"

#include <algorithm>
#include <bit>
#include <format>
#include <new>

namespace biwa::graphics {
namespace {

constexpr std::uint32_t kGetSyncpoint = 0xc0080002;
constexpr std::uint32_t kReadSyncpoint = 0xc0080014;
constexpr std::uint32_t kSetSubmitTimeout = 0x40040007;
constexpr std::uint32_t kSubmit = 0xc0000001;
constexpr std::uint32_t kMapBuffer = 0xc0000009;
constexpr std::uint32_t kUnmapBuffer = 0xc000000a;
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
                       call == DriverCall::kClose ? "NvOsDrvClose" :
                       call == DriverCall::kFenceWait ? "NvRmFenceWait" : "NvOsDrvIoctl";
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

// Process one submission while holding the driver lock. Publish the
// syncpoint only after all writes for the corresponding picture complete.
BiwaNsoResult NvnFrame::SubmitMedia(BiwaCpu& cpu, BiwaNsoContext& context, DriverFile& channel,
                                           std::string_view path) {
    constexpr auto name = "NvOsDrvIoctl";
    const auto request = static_cast<std::uint32_t>(cpu.x[1]);
    const auto bytes = (request >> 16) & 0x3fff;
    if (!channel.bound_nvmap || static_cast<std::uint32_t>(cpu.x[3]) != 8 || bytes < 16 || bytes % 4) {
        return Stop(name, "invalid nvhost submit layout or unbound channel");
    }
    std::vector<std::uint32_t> words(bytes / 4);
    if (!biwa_checked_read(&context, cpu.x[2], words.data(), bytes)) return Fault(context, cpu.x[2]);
    // Header, command buffers, relocations with a shift per entry, syncpoint
    // increments and optional output fences. Check all counts before indexing.
    const std::uint64_t buffers = words[0], relocs = words[1], increments = words[2], fences = words[3];
    if (4 + 3 * buffers + 5 * relocs + 5 * increments + fences != words.size()) {
        return Stop(name, "invalid nvhost submit counts");
    }
    // The SDK patches command words after MAP_BUFFER. Check the exact word
    // against the channel-local DMA translation before trusting any methods.
    const auto reloc_start = 4 + 3 * buffers;
    for (std::size_t i = 0; i < relocs; ++i) {
        const auto index = reloc_start + 4 * i;
        const auto source = nvmap_objects_.find(words[index]);
        const auto patch = words[index + 1], target = words[index + 2], offset = words[index + 3];
        const auto shift = words[reloc_start + 4 * relocs + i];
        const auto mapping = std::ranges::find_if(channel.mappings, [target](const auto& item) {
            return item.second.handle == target;
        });
        if (source == nvmap_objects_.end() || !source->second.address || patch % 4 ||
            patch > source->second.size - 4 || mapping == channel.mappings.end() ||
            offset >= mapping->second.size || shift >= 32) {
            return Stop(name, std::format("invalid nvhost relocation {}", i));
        }
        const auto address = source->second.address + patch;
        std::uint32_t actual = 0;
        if (!biwa_checked_read(&context, address, &actual, sizeof(actual))) return Fault(context, address);
        if (actual != ((mapping->first + offset) >> shift)) {
            return Stop(name, std::format("nvhost relocation {} does not match the channel mapping", i));
        }
    }
    Host1xInspection stream;
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < buffers; ++i) {
        const auto index = 4 + i * 3;
        const auto object = nvmap_objects_.find(words[index]);
        const auto offset = words[index + 1], count = words[index + 2];
        const auto length = std::uint64_t{count} * 4;
        if (object == nvmap_objects_.end() || !object->second.address || offset % 4 || !count ||
            offset + length > object->second.size) {
            return Stop(name, std::format("invalid nvhost command buffer {} (offset {:#x}, words {})", i, offset, count));
        }
        const auto address = object->second.address + offset;
        if (!context.probe || !context.probe(context.state, address, static_cast<std::size_t>(length), false)) {
            return Fault(context, address);
        }
        std::array<std::uint32_t, 256> chunk;
        for (std::size_t pos = 0; pos < count;) {
            const auto n = std::min(chunk.size(), count - pos);
            const auto start = address + pos * sizeof(chunk[0]);
            if (!biwa_checked_read(&context, start, chunk.data(), n * sizeof(chunk[0]))) return Fault(context, start);
            if (const auto error = stream.Feed(std::span(chunk).first(n)); !error.empty()) {
                return Stop(name, std::format("{} submit {:#x} buffer {}: {}", path, request, i, error));
            }
            pos += n;
        }
        if (!stream.Complete()) return Stop(name, "truncated host1x packet");
        total += count;
    }
    std::string picture;
    if (stream.first_vp9 && channel.device == DriverDevice::kNvdec) {
        // NVDEC buffer methods carry DMA addresses in units of 256 bytes.
        // Require the entire requested range to lie inside one live mapping.
        const auto resolve = [&](std::uint32_t units, std::uint32_t length) -> std::uint64_t {
            if (!length || units > (UINT32_MAX >> 8)) return 0;
            const auto address = units << 8;
            auto entry = channel.mappings.upper_bound(address);
            if (entry == channel.mappings.begin()) return 0;
            --entry;
            const auto offset = address - entry->first;
            const auto& mapping = entry->second;
            if (offset >= mapping.size || length > mapping.size - offset) return 0;
            const auto object = nvmap_objects_.find(mapping.handle);
            if (object == nvmap_objects_.end() || !object->second.address) return 0;
            return object->second.address + offset;
        };
        // The Tegra layout starts the three reference pictures at 0x48.
        // The current picture follows three 8-byte dimension/stride records.
        constexpr auto current = 0x48 + 3 * 8;
        const auto setup = resolve(stream.first_vp9->setup, current + 9);
        if (!setup) return Stop(name, "unmapped NVDEC VP9 picture setup");
        std::uint32_t length = 0;
        std::array<std::uint16_t, 4> dimensions{};
        std::uint8_t flags = 0;
        if (!biwa_checked_read(&context, setup + 0x30, &length, sizeof(length)) ||
            !biwa_checked_read(&context, setup + current, dimensions.data(), sizeof(dimensions)) ||
            !biwa_checked_read(&context, setup + current + 8, &flags, sizeof(flags))) return Fault(context, setup);
        if (!dimensions[0] || !dimensions[1]) return Stop(name, "invalid NVDEC VP9 dimensions");
        const auto input = resolve(stream.first_vp9->input, length);
        if (!input) return Stop(name, std::format("invalid NVDEC VP9 input range, bytes={}", length));
        if (!context.probe || !context.probe(context.state, input, length, false)) return Fault(context, input);
        picture = std::format(" vp9={}x{} strides={}/{} key_frame={} input_bytes={}", dimensions[0],
                              dimensions[1], dimensions[2], dimensions[3], (flags & 1) != 0, length);
        if (flags & 1) {
            std::array<std::uint8_t, 5> prefix{};
            const auto n = std::min<std::size_t>(length, prefix.size());
            if (!biwa_checked_read(&context, input, prefix.data(), n)) return Fault(context, input);
            const auto has_prefix = HasVp9KeyframePrefix(std::span(prefix).first(n));
            picture += std::format(" vp9_keyframe_prefix={}", has_prefix);
            if (stream.first_vp9->probabilities && !has_prefix) {
                // nvdec_vp9_pic_s and nvdec_vp9EntropyProbs_t. The latter has
                // 45 32-byte rows before four padded coefficient tables.
                vp9::Picture params{};
                vp9::Probabilities probs{};
                if (!resolve(stream.first_vp9->setup, params.size())) return Stop(name, "truncated VP9 parameters");
                const auto table = resolve(*stream.first_vp9->probabilities, probs.size());
                if (!table) return Stop(name, "unmapped NVDEC VP9 probability table");
                if (!biwa_checked_read(&context, setup + 0x30, params.data() + 0x30, params.size() - 0x30))
                    return Fault(context, setup);
                if (params[0x34] || params[0x35] || params[0x36] || params[0x37])
                    return Stop(name, "unsupported encrypted VP9 input");
                if (!biwa_checked_read(&context, table, probs.data(), probs.size())) return Fault(context, table);
                if (length > 16 * 1024 * 1024) return Stop(name, "VP9 keyframe exceeds 16 MiB limit");
                std::vector<std::uint8_t> tiles(length);
                if (!biwa_checked_read(&context, input, tiles.data(), length)) return Fault(context, input);
                const auto key = vp9::AssembleKeyframe(params, probs, tiles);
                if (!key) return Stop(name, std::format("NVDEC VP9: {}", key.error()));
                picture += std::format(" vp9_headers={}/{} packet_sha256={}", key->uncompressed_size,
                                       key->compressed_size, ToHex(Sha256Of(std::as_bytes(std::span(key->packet)))));
                const auto decoded = vp9::DecodeKeyframe(key->packet, dimensions[0], dimensions[1]);
                if (!decoded) return Stop(name, std::format("NVDEC VP9: {}", decoded.error()));
                if (!stream.CanSubmitVp9() || increments != 1 || fences != 1 || params[0x40] != 0)
                    return Stop(name, std::format("unsupported VP9 submit or surface format {:#x}{}", params[0x40], picture));
                const auto sync = words.size() - 6;
                // One OP_DONE increment, no waitbase, no externally supplied fence.
                if (!channel.syncpoint_id || words[sync] != channel.syncpoint_id || words[sync + 1] != 1 ||
                    words[sync + 2] != UINT32_MAX || words[sync + 3] || words[sync + 4] ||
                    *stream.increment != (0x100u | channel.syncpoint_id))
                    return Stop(name, "unsupported VP9 syncpoint increment");

                const unsigned width = dimensions[0], height = dimensions[1];
                const auto y_size = NvdecPlaneBytes(dimensions[2], height);
                const auto uv_size = NvdecPlaneBytes(dimensions[3], height / 2);
                if (width > dimensions[2] || width > dimensions[3] || !y_size || !uv_size)
                    return Stop(name, "invalid NVDEC VP9 surface stride");
                // nvdec_status_s. Report decoded macroblocks and intra 8x8
                // blocks. Hardware performance statistics are unavailable.
                std::array<std::uint32_t, 14> status{};
                status[0] = ((width + 15) / 16) * ((height + 15) / 16);
                status[4] = ((width + 7) / 8) * ((height + 7) / 8);
                const auto fence = cpu.x[2] + bytes - 4;
                struct Range { std::uint64_t address; std::uint32_t size; };
                const std::array ranges{
                    Range{resolve(stream.luma, y_size), y_size},
                    Range{resolve(stream.chroma, uv_size), uv_size},
                    Range{resolve(stream.status, sizeof(status)), sizeof(status)},
                    Range{cpu.x[2], bytes}};
                for (unsigned i = 0; i < ranges.size(); ++i) {
                    const auto [address, size] = ranges[i];
                    if (!address) return Stop(name, "unmapped NVDEC VP9 output");
                    for (unsigned j = 0; j < i; ++j) {
                        if (address < ranges[j].address + ranges[j].size && ranges[j].address < address + size)
                            return Stop(name, "overlapping NVDEC VP9 outputs");
                    }
                    if (!context.probe(context.state, address, size, true)) return Fault(context, address);
                }
                // Preserve unused bytes in partially filled GOBs. Stage both
                // planes before modifying any guest memory.
                std::vector<std::uint8_t> y(y_size), uv(uv_size);
                if (!biwa_checked_read(&context, ranges[0].address, y.data(), y_size))
                    return Fault(context, ranges[0].address);
                if (!biwa_checked_read(&context, ranges[1].address, uv.data(), uv_size))
                    return Fault(context, ranges[1].address);
                const std::span pixels(*decoded);
                if (!TileNvdecPlane(y, dimensions[2], pixels.first(width * height), width, height) ||
                    !TileNvdecPlane(uv, dimensions[3], pixels.subspan(width * height), width, height / 2))
                    return Stop(name, "invalid decoded NVDEC VP9 plane");
                const auto threshold = channel.syncpoint_value + 1u;
                if (!biwa_checked_write(&context, ranges[0].address, y.data(), y_size))
                    return Fault(context, ranges[0].address);
                if (!biwa_checked_write(&context, ranges[1].address, uv.data(), uv_size))
                    return Fault(context, ranges[1].address);
                if (!biwa_checked_write(&context, ranges[2].address, status.data(), sizeof(status)))
                    return Fault(context, ranges[2].address);
                if (!biwa_checked_write(&context, fence, &threshold, sizeof(threshold))) return Fault(context, fence);
                channel.syncpoint_value = threshold;
                cpu.x[0] = 0;
                return BIWA_NSO_OK;
            }
        }
    }
    picture += std::format(" syncpoint={} threshold={}", channel.syncpoint_id, channel.syncpoint_value);
    return Stop(name, std::format("unsupported {} submit {:#x}: buffers={} words={} relocations={} "
                                  "syncpoint_increments={} fences={} mapped_buffers={} timeout_ms={} "
                                  "last_class={:#x} nvdec_methods={} codec_id={} executes={}{}",
                                  path, request, buffers, total, relocs, increments, fences,
                                  channel.mappings.size(), channel.submit_timeout_ms, stream.class_id,
                                  stream.nvdec_methods, stream.CodecLabel(),
                                  stream.executes, picture));
}

BiwaNsoResult NvnFrame::MapMediaBuffers(BiwaCpu& cpu, BiwaNsoContext& context, DriverFile& channel, bool unmap) {
    constexpr auto name = "NvOsDrvIoctl";
    // NvOs passes the entry stride in W3. The ioctl encodes the whole inline
    // array following a 12-byte header (count, reserved word, cache flag).
    const auto bytes = (static_cast<std::uint32_t>(cpu.x[1]) >> 16) & 0x3fff;
    if (!channel.bound_nvmap || static_cast<std::uint32_t>(cpu.x[3]) != 8 || bytes < 12 || (bytes - 12) % 8) {
        return Stop(name, "invalid nvhost buffer mapping layout or unbound channel");
    }
    const auto arg = cpu.x[2];
    std::vector<std::uint32_t> words(bytes / 4);
    if (!context.probe || !context.probe(context.state, arg, bytes, true) ||
        !biwa_checked_read(&context, arg, words.data(), bytes)) return Fault(context, arg);
    if (words[0] != (bytes - 12) / 8 || (words[2] & 0xff) != 0) {
        return Stop(name, "invalid nvhost mapping count or unsupported cache flag");
    }

    // Stage the whole batch. A bad later handle or a failed reply must leave
    // both the guest array and the live mapping reference counts unchanged.
    auto mappings = channel.mappings;
    for (std::size_t i = 3; i < words.size(); i += 2) {
        const auto handle = words[i];
        const auto object = nvmap_objects_.find(handle);
        if (object == nvmap_objects_.end() || !object->second.address) {
            return Stop(name, std::format("unallocated nvhost buffer handle {:#x}", handle));
        }
        const auto found = std::ranges::find_if(mappings, [handle](const auto& item) {
            return item.second.handle == handle;
        });
        if (unmap) {
            if (found == mappings.end()) return Stop(name, "nvhost buffer is not mapped on this channel");
            if (--found->second.references == 0) mappings.erase(found);
            words[i + 1] = 0;
        } else if (found != mappings.end()) {
            if (found->second.references == UINT32_MAX) return Stop(name, "nvhost mapping references exhausted");
            ++found->second.references;
            words[i + 1] = found->first;
        } else {
            // Reserve page zero and reuse holes in the 32-bit device address space.
            const auto size = object->second.size;
            std::uint64_t base = kPage;
            for (const auto& [address, mapping] : mappings) {
                if (base + size <= address) break;
                base = std::uint64_t{address} + mapping.size;
            }
            if (base + size > (UINT64_C(1) << 32)) return Stop(name, "nvhost address space exhausted");
            words[i + 1] = static_cast<std::uint32_t>(base);
            mappings.emplace(words[i + 1], MediaMapping{handle, size, 1});
        }
    }
    if (!biwa_checked_write(&context, arg, words.data(), bytes)) return Fault(context, arg);
    channel.mappings.swap(mappings);
    cpu.x[0] = 0;
    return BIWA_NSO_OK;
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
    if (call == DriverCall::kFenceWait) {
        // NvRmFenceWait(device, {syncpoint, threshold}*, timeout_ms).
        // Synchronous submissions complete while holding the driver lock.
        // Never block with the lock held or invent completion for future work.
        std::array<std::uint32_t, 2> fence;
        if (!biwa_checked_read(&context, cpu.x[1], fence.data(), sizeof(fence))) return Fault(context, cpu.x[1]);
        const auto owner = std::ranges::find_if(driver_files_, [&](const auto& item) {
            return item.second.syncpoint_id == fence[0];
        });
        if (!fence[0] || owner == driver_files_.end()) return Stop(name, "unknown nvhost syncpoint");
        const auto current = owner->second.syncpoint_value;
        if (current - fence[1] < 0x80000000u) {
            cpu.x[0] = 0;
        } else if (static_cast<std::uint32_t>(cpu.x[2]) == 0) {
            cpu.x[0] = 5;  // NvError_Timeout on an unsatisfied poll
        } else {
            return Stop(name, std::format("pending syncpoint {} at {}, waiting for {}", fence[0], current, fence[1]));
        }
        return BIWA_NSO_OK;
    }
    const auto fd = static_cast<std::uint32_t>(cpu.x[0]);
    const auto file = driver_files_.find(fd);
    if (file == driver_files_.end()) return Stop(name, std::format("unknown driver descriptor {}", fd));
    auto& channel = file->second;
    if (call == DriverCall::kClose) {
        if (fd == nvmap_fd_) {
            nvmap_objects_.clear();
            nvmap_fd_ = 0;
            for (auto& entry : driver_files_) {
                entry.second.bound_nvmap = 0;
                entry.second.mappings.clear();
            }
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
        const auto operation = request & 0xc000ffffu;
        if (!control && operation == kSubmit) return SubmitMedia(cpu, context, channel, path);
        if (!control && (operation == kMapBuffer || operation == kUnmapBuffer)) {
            return MapMediaBuffers(cpu, context, channel, operation == kUnmapBuffer);
        }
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
            for (const auto& entry : driver_files_) {
                if (std::ranges::any_of(entry.second.mappings, [handle](const auto& mapping) {
                        return mapping.second.handle == handle;
                    })) return Stop(name, "cannot free an active nvhost mapping");
            }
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
