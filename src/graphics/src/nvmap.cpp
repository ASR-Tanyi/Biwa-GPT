// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/fault_history.h"
#include "biwa/graphics/nvn.h"
#include "biwa/runtime/mem_access.h"
#include "host1x.h"
#include "vp9.h"
#include "block_linear.h"
#include "biwa/core/hex.h"
#include "biwa/core/sha256.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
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
constexpr std::uint32_t kFromId = 0xc0080103;
constexpr std::uint32_t kParam = 0xc00c0109;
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
                       call == DriverCall::kChannelWait ? "NvRmChannelSyncPointWaitTimeout" :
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
    // Persistent MAP_BUFFER submissions arrive prepatched. Otherwise pin
    // the relocation targets only until OP_DONE and patch our private copy
    // of the command stream. Do not expose temporary IOVAs to later submits.
    const bool transient = channel.mappings.empty() && relocs;
    auto mappings = channel.mappings;
    std::uint64_t next_address = kPage;
    std::map<std::uint64_t, std::uint32_t> patches;
    const auto reloc_start = 4 + 3 * buffers;
    for (std::size_t i = 0; i < relocs; ++i) {
        const auto index = reloc_start + 4 * i;
        const auto source = nvmap_objects_.find(words[index]);
        const auto patch = words[index + 1], target = words[index + 2], offset = words[index + 3];
        const auto shift = words[reloc_start + 4 * relocs + i];
        const auto object = nvmap_objects_.find(target);
        if (source == nvmap_objects_.end() || !source->second.address || patch % 4 ||
            patch > source->second.size - 4 || object == nvmap_objects_.end() || !object->second.address ||
            offset >= object->second.size || shift >= 32) {
            return Stop(name, std::format("invalid nvhost relocation {} on {} after {}: "
                                          "source={:#x}+{:#x} target={:#x}+{:#x} shift={}",
                                          i, path, channel.syncpoint_value, words[index], patch,
                                          target, offset, shift));
        }
        auto mapping = std::ranges::find_if(mappings, [target](const auto& item) {
            return item.second.handle == target;
        });
        if (mapping == mappings.end()) {
            if (!transient) return Stop(name, "invalid nvhost relocation to unmapped target");
            const auto size = object->second.size;
            if (next_address + size > (UINT64_C(1) << 32)) return Stop(name, "nvhost address space exhausted");
            mapping = mappings.emplace(static_cast<std::uint32_t>(next_address), MediaMapping{target, size, 1}).first;
            next_address += size;
        }
        const auto address = source->second.address + patch;
        const auto value = (mapping->first + offset) >> shift;
        if (transient) {
            if (!patches.emplace(address, value).second) return Stop(name, "duplicate nvhost relocation");
        } else {
            std::uint32_t actual = 0;
            if (!biwa_checked_read(&context, address, &actual, sizeof(actual))) return Fault(context, address);
            if (actual != value)
                return Stop(name, std::format("nvhost relocation {} does not match the channel mapping", i));
        }
    }
    const bool trace_media = std::getenv("BIWA_TRACE_VP9") != nullptr;
    std::string commands;
    // OP_DONE with one increment, no waitbase or externally supplied fence.
    const auto valid_increment = [&](std::uint32_t value) {
        if (increments != 1 || fences != 1 || !channel.syncpoint_id) return false;
        const auto sync = words.size() - 6;
        return words[sync] == channel.syncpoint_id && words[sync + 1] == 1 &&
               words[sync + 2] == UINT32_MAX && !words[sync + 3] && !words[sync + 4] &&
               value == (0x100u | channel.syncpoint_id);
    };
    const auto complete = [&]() -> BiwaNsoResult {
        const auto fence = cpu.x[2] + bytes - 4;
        const auto threshold = channel.syncpoint_value + 1u;
        if (!biwa_checked_write(&context, fence, &threshold, sizeof(threshold))) return Fault(context, fence);
        channel.syncpoint_value = threshold;
        runtime::FaultHistory::Add(runtime::FaultHistory::Media,"nvdec",cpu,channel.syncpoint_id,threshold,fence);
        cpu.x[0] = 0;
        return BIWA_NSO_OK;
    };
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
            // NvRmStreamBegin flushes a standalone NONINCR INCR_SYNCPT
            // when rolling over the command buffer. No picture is submitted.
            if (buffers == 1 && !relocs && count == 2 && channel.decoder &&
                chunk[0] == 0x20000001 && valid_increment(chunk[1])) return complete();
            auto patch = patches.lower_bound(start);
            while (patch != patches.end() && patch->first - start < n * sizeof(chunk[0])) {
                chunk[(patch->first - start) / sizeof(chunk[0])] = patch->second;
                patch = patches.erase(patch);
            }
            if (trace_media && total + pos < 128) {
                commands += " |";
                for (auto word : std::span(chunk).first(std::min<std::size_t>(n, 128 - total - pos)))
                    commands += std::format(" {:08x}", word);
            }
            if (const auto error = stream.Feed(std::span(chunk).first(n)); !error.empty()) {
                return Stop(name, std::format("{} submit {:#x} buffer {}: {}", path, request, i, error));
            }
            pos += n;
        }
        if (!stream.Complete()) return Stop(name, "truncated host1x packet");
        total += count;
    }
    if (!patches.empty()) return Stop(name, "nvhost relocation outside command buffers");
    for (const auto& wait : stream.waits) {
        const auto owner = std::ranges::find_if(driver_files_, [&](const auto& file) {
            return file.second.syncpoint_id == wait.id;
        });
        if (!wait.id || owner == driver_files_.end()) return Stop(name, "unknown host1x wait syncpoint");
        if (owner->second.syncpoint_value - wait.threshold >= 0x80000000u)
            return Stop(name, std::format("pending host1x syncpoint {} at {}, waiting for {}",
                                          wait.id, owner->second.syncpoint_value, wait.threshold));
    }
    if (trace_media && !stream.CanSubmitVp9()) {
        const auto info = std::format("{} channel={} threshold={} words={} increments={} fences={}{}\n",
                                      path, channel.syncpoint_id, channel.syncpoint_value, total,
                                      increments, fences, commands);
        std::fputs(info.c_str(), stderr);
    }
    std::string picture;
    if (stream.first_vp9 && channel.device == DriverDevice::kNvdec) {
        // NVDEC buffer methods carry DMA addresses in units of 256 bytes.
        // Require the entire requested range to lie inside one live mapping.
        const auto resolve = [&](std::uint32_t units, std::uint32_t length) -> std::uint64_t {
            if (!length || units > (UINT32_MAX >> 8)) return 0;
            const auto address = units << 8;
            auto entry = mappings.upper_bound(address);
            if (entry == mappings.begin()) return 0;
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
        if (trace_media) {
            vp9::Picture info{};
            if (resolve(stream.first_vp9->setup, info.size()) &&
                biwa_checked_read(&context, setup + 0x48, info.data() + 0x48, info.size() - 0x48)) {
                auto trace = std::format("VP9 #{} bytes={} dst={:x}/{:x} refs={:x}/{:x} {:x}/{:x} {:x}/{:x} "
                                         "prob={:x} count={:x} setup=",
                                         channel.syncpoint_value + 1, length, stream.luma, stream.chroma,
                                         stream.ref_y[0], stream.ref_uv[0], stream.ref_y[1], stream.ref_uv[1],
                                         stream.ref_y[2], stream.ref_uv[2], stream.first_vp9->probabilities.value_or(0),
                                         stream.counters.value_or(0));
                for (unsigned i = 0x48; i <= 0x83; ++i) trace += std::format("{:02x}", info[i]);
                std::fprintf(stderr, "%s\n", trace.c_str());
            }
        }
        if (flags & 1) {
            std::array<std::uint8_t, 5> prefix{};
            const auto n = std::min<std::size_t>(length, prefix.size());
            if (!biwa_checked_read(&context, input, prefix.data(), n)) return Fault(context, input);
            picture += std::format(" vp9_keyframe_prefix={}", HasVp9KeyframePrefix(std::span(prefix).first(n)));
        }
        if (stream.first_vp9->probabilities || stream.CanSubmitVp9()) {
            // nvdec_vp9_pic_s and nvdec_vp9EntropyProbs_t. The latter has
            // 45 32-byte rows before four padded coefficient tables.
            vp9::Picture params{};
            vp9::Probabilities probs{};
            if (!resolve(stream.first_vp9->setup, params.size())) return Stop(name, "truncated VP9 parameters");
            const auto table = resolve(stream.first_vp9->probabilities.value_or(0), probs.size());
            if (stream.first_vp9->probabilities && !table) return Stop(name, "unmapped NVDEC VP9 probability table");
            if (!biwa_checked_read(&context, setup + 0x30, params.data() + 0x30, params.size() - 0x30))
                return Fault(context, setup);
            if (params[0x34] || params[0x35] || params[0x36] || params[0x37])
                return Stop(name, "unsupported encrypted VP9 input");
            if (table && !biwa_checked_read(&context, table, probs.data(), probs.size())) return Fault(context, table);
            if (length > 16 * 1024 * 1024) return Stop(name, "VP9 frame exceeds 16 MiB limit");
            std::vector<std::uint8_t> tiles(length);
            if (!biwa_checked_read(&context, input, tiles.data(), length)) return Fault(context, input);
            if (!stream.CanSubmitVp9() || increments != 1 || fences != 1 || params[0x40] != 0)
                return Stop(name, std::format("unsupported VP9 #{} format={:#x} words={} methods={} "
                                              "executes={} increments={} fences={}{}",
                                              channel.syncpoint_value + 1, params[0x40], total,
                                              stream.nvdec_methods, stream.executes, increments, fences, picture));
            if (!valid_increment(*stream.increment))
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
            if (flags & 33) status[4] = ((width + 7) / 8) * ((height + 7) / 8);
            struct Range { std::uint64_t address; std::uint32_t size; };
            std::vector<Range> ranges{
                Range{resolve(stream.luma, y_size), y_size},
                Range{resolve(stream.chroma, uv_size), uv_size},
                Range{resolve(stream.status, sizeof(status)), sizeof(status)},
                Range{cpu.x[2], bytes}};
            constexpr auto count_bytes = sizeof(vp9::Frame::counts);
            if (stream.counters) ranges.push_back({resolve(*stream.counters, count_bytes), count_bytes});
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
            const vp9::Surface output{ranges[0].address, ranges[1].address, width, height};
            std::array<vp9::Surface, 3> refs{};
            if (table && !(flags & 33)) {
                const auto word = [&](unsigned off) {
                    return static_cast<unsigned>(params[off] | params[off + 1] << 8);
                };
                for (unsigned i = 0; i < refs.size(); ++i) {
                    const unsigned off = 0x48 + 8 * i;
                    const unsigned w = word(off), h = word(off + 2);
                    const unsigned ys = word(off + 4), uvs = word(off + 6);
                    refs[i] = {resolve(stream.ref_y[i], NvdecPlaneBytes(ys, h)),
                               resolve(stream.ref_uv[i], NvdecPlaneBytes(uvs, h / 2)), w, h};
                    if (!w || w > ys || w > uvs || !refs[i].y || !refs[i].uv)
                        return Stop(name, "invalid NVDEC VP9 reference range");
                }
            }
            if (!channel.decoder) channel.decoder = std::make_shared<vp9::Session>();
            const auto decoded = table ? channel.decoder->DecodeTiles(params, probs, tiles, output, refs)
                                       : channel.decoder->DecodePacket(tiles, width, height);
            if (!decoded)
                return Stop(name, std::format("NVDEC VP9 #{}: {}{}", channel.syncpoint_value + 1,
                                              decoded.error(), picture));
            const std::span pixels(decoded->pixels);
            if (trace_media) {
                const auto trace = std::format("VP9 Y={:x} refs={:x}/{:x}/{:x} nv12={}\n", output.y,
                                               refs[0].y, refs[1].y, refs[2].y,
                                               ToHex(Sha256Of(std::as_bytes(pixels))));
                std::fputs(trace.c_str(), stderr);
            }
            if (!TileNvdecPlane(y, dimensions[2], pixels.first(width * height), width, height) ||
                !TileNvdecPlane(uv, dimensions[3], pixels.subspan(width * height), width, height / 2))
                return Stop(name, "invalid decoded NVDEC VP9 plane");
            if (!biwa_checked_write(&context, ranges[0].address, y.data(), y_size))
                return Fault(context, ranges[0].address);
            if (!biwa_checked_write(&context, ranges[1].address, uv.data(), uv_size))
                return Fault(context, ranges[1].address);
            if (!biwa_checked_write(&context, ranges[2].address, status.data(), sizeof(status)))
                return Fault(context, ranges[2].address);
            if (stream.counters &&
                !biwa_checked_write(&context, ranges[4].address, decoded->counts.data(), count_bytes))
                return Fault(context, ranges[4].address);
            return complete();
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
    if (call == DriverCall::kFenceWait || call == DriverCall::kChannelWait) {
        // Both SDK interfaces wait on the same hardware timeline. All
        // submits complete synchronously, so no host event is necessary.
        std::array<std::uint32_t, 2> fence{};
        std::uint32_t timeout;
        if (call == DriverCall::kChannelWait) {
            // NvRmChannelSyncPointWaitTimeout(device, id, threshold, semaphore, timeout_ms).
            if (cpu.x[3]) return Stop(name, "unsupported channel wait semaphore");
            fence = {static_cast<std::uint32_t>(cpu.x[1]), static_cast<std::uint32_t>(cpu.x[2])};
            timeout = static_cast<std::uint32_t>(cpu.x[4]);
        } else {
            // NvRmFenceWait(device, {syncpoint, threshold}*, timeout_ms).
            if (!biwa_checked_read(&context, cpu.x[1], fence.data(), sizeof(fence))) return Fault(context, cpu.x[1]);
            timeout = static_cast<std::uint32_t>(cpu.x[2]);
        }
        const auto owner = std::ranges::find_if(driver_files_, [&](const auto& item) {
            return item.second.syncpoint_id == fence[0];
        });
        if (!fence[0] || owner == driver_files_.end()) return Stop(name, "unknown nvhost syncpoint");
        const auto current = owner->second.syncpoint_value;
        runtime::FaultHistory::Add(runtime::FaultHistory::Media,"fence",cpu,fence[0],fence[1],current,timeout);
        if (current - fence[1] < 0x80000000u) {
            cpu.x[0] = 0;
        } else if (!timeout) {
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
        runtime::FaultHistory::Add(runtime::FaultHistory::Media,"close",cpu,fd,channel.syncpoint_id,channel.syncpoint_value);
        if (fd == nvmap_fd_) {
            nvmap_objects_.clear();
            nvmap_fd_ = 0;
            for (auto& entry : driver_files_) {
                entry.second.bound_nvmap = 0;
                entry.second.mappings.clear();
                entry.second.decoder.reset();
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
    if (request != kCreate && request != kAlloc && request != kFree && request != kGetId &&
        request != kFromId && request != kParam) {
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
        // VIC session teardown frees both optional handles, even when
        // only the first was allocated. Zero is the null handle.
        if (request == kFree && !handle) {
            cpu.x[0] = 4;  // NvError_BadParameter
            return BIWA_NSO_OK;
        }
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
        } else if (request == kParam) {
            if (words[1] != 1) return Stop(name, std::format("unsupported NvMap parameter {}", words[1]));
            words[2] = object.size;
            if (!reply()) return Fault(context, arg);
        } else if (request == kFromId) {
            if (!object.address || object.imports == UINT32_MAX) return Stop(name, "invalid NvMap import");
            words[1] = handle;
            if (!reply()) return Fault(context, arg);
            ++object.imports;
        } else if (request == kGetId) {
            // This single-client device has one ID namespace per launch.
            words[0] = handle;
            if (!reply()) return Fault(context, arg);
        } else {
            if (object.imports) {
                words[2] = words[3] = 0;
                words[4] = object.size;
                words[5] = 1;  // still owned, do not release the backing allocation
                if (!reply()) return Fault(context, arg);
                --object.imports;
                cpu.x[0] = 0;
                return BIWA_NSO_OK;
            }
            if (object.owner_pool) return Stop(name, "cannot free the NVN pool's borrowed handle");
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
            // DMA addresses can change at every submit. The allocation,
            // unlike the temporary mapping, owns the reference identity.
            for (auto& [id, file] : driver_files_)
                if (file.decoder) file.decoder->Unmap(object.address, object.size);
            nvmap_objects_.erase(found);
        }
    }
    cpu.x[0] = 0;
    return BIWA_NSO_OK;
}

}  // namespace biwa::graphics
