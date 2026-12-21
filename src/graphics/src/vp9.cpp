// SPDX-License-Identifier: GPL-3.0-or-later
#include "vp9.h"
#include "../../../third_party/libvpx/nvdec.h"
#include "../../../third_party/libvpx/vp9_defaults.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <memory>
#include <mutex>

#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>

namespace biwa::graphics::vp9 {
namespace {

struct Bits {
    std::vector<std::uint8_t> bytes;
    unsigned used = 0;

    void Write(unsigned value, unsigned count = 1) {
        while (count) {
            if (!used) bytes.push_back(0);
            bytes.back() |= ((value >> --count) & 1) << (7 - used);
            used = (used + 1) % 8;
        }
    }

    void Signed(int value, unsigned magnitude_bits) {
        Write(std::abs(value), magnitude_bits);
        Write(value < 0);
    }
};

// VP9 Boolean arithmetic coding. Keep the normalized interval in 1/256
// units. Propagate carries into earlier output bits before emitting the
// next high bit. The leading zero marker guarantees space for a carry.
class BoolEncoder {
    Bits out_;
    unsigned low_ = 0;
    unsigned range_ = 255;

public:
    BoolEncoder() { Put(false); }

    void Put(bool bit, unsigned probability = 128) {
        const unsigned split = 1 + (((range_ - 1) * probability) >> 8);
        if (bit) {
            low_ += split;
            range_ -= split;
        } else {
            range_ = split;
        }
        while (range_ < 128) {
            if (low_ >= 256) {
                unsigned carry = out_.used ? 256 >> out_.used : 1;
                for (auto it = out_.bytes.rbegin(); carry && it != out_.bytes.rend(); ++it) {
                    carry += *it;
                    *it = static_cast<std::uint8_t>(carry);
                    carry >>= 8;
                }
            }
            out_.Write(low_ >> 7);
            low_ = (low_ & 127) << 1;
            range_ <<= 1;
        }
    }

    void Literal(unsigned value, unsigned count) {
        while (count) Put((value >> --count) & 1);
    }

    // Invert the recentering and the 13-spaced probability permutation
    // from the VP9 inv_remap_prob syntax, then write a terminated subexp.
    void Update(int old_value, int value) {
        Put(value != old_value, 252);
        if (value == old_value) return;
        int midpoint = old_value - 1, v = value - 1;
        if (midpoint >= 128) {
            midpoint = 254 - midpoint;
            v = 254 - v;
        }
        const int index = (v > 2 * midpoint ? v : 2 * std::abs(v - midpoint) - (v < midpoint)) - 1;
        const unsigned code = index % 13 == 6 ? index / 13 : 20 + index - (index + 6) / 13;
        Put(code >= 16);
        if (code < 16) return Literal(code, 4);
        Put(code >= 32);
        if (code < 32) return Literal(code - 16, 4);
        Put(code >= 64);
        if (code < 64) return Literal(code - 32, 5);
        if (code < 129) return Literal(code - 64, 7);
        Literal(code + 1, 8);
    }

    std::vector<std::uint8_t> Finish() {
        Literal(0, 32);
        // Retain complete bytes preceding the final 16 flush bits.
        out_.bytes.resize(out_.bytes.size() - 2 - (out_.used != 0));
        if ((out_.bytes.back() & 0xe0) == 0xc0) out_.bytes.push_back(0);
        return std::move(out_.bytes);
    }
};

std::vector<std::uint8_t> Compressed(const Probabilities& table, unsigned tx, bool lossless) {
    BoolEncoder coder;
    if (!lossless) {
        coder.Literal(std::min(tx, 3u), 2);
        if (tx >= 3) coder.Put(tx == 4);
    }
    if (tx == 4) {
        for (unsigned i = 0; i < kTransformDefaults.size(); ++i) {
            const auto prob = table[33 * 32 + 80 + i];
            if (!prob) return {};
            coder.Update(kTransformDefaults[i], prob);
        }
    }
    for (unsigned size = 0; size <= std::min(tx, 3u); ++size) {
        // The hardware pads each triplet to four bytes and each band
        // to six contexts, even for the three-context DC band.
        std::array<std::uint8_t, 396> values;
        unsigned n = 0;
        for (unsigned context = 0; context < 144; ++context) {
            if (context % 36 >= 3 && context % 36 < 6) continue;
            for (unsigned node = 0; node < 3; ++node) {
                const auto prob = table[45 * 32 + size * 576 + context * 4 + node];
                if (!prob) return {};
                values[n++] = prob;
            }
        }
        const auto defaults = std::span(kCoefficientDefaults).subspan(size * values.size(), values.size());
        const bool changed = !std::ranges::equal(defaults, values);
        coder.Put(changed);
        if (changed) {
            for (unsigned i = 0; i < values.size(); ++i) coder.Update(defaults[i], values[i]);
        }
    }
    for (unsigned i = 0; i < kSkipDefaults.size(); ++i) {
        const auto prob = table[41 * 32 + 23 + i];
        if (!prob) return {};
        coder.Update(kSkipDefaults[i], prob);
    }
    return coder.Finish();
}

bool ValidTiles(std::span<const std::uint8_t> tiles, unsigned count) {
    // Tile lengths are big endian. The last tile occupies the remainder.
    while (--count) {
        if (tiles.size() < 4) return false;
        std::uint32_t length = 0;
        for (auto byte : tiles.first(4)) length = (length << 8) | byte;
        if (!length || length > tiles.size() - 4) return false;
        tiles = tiles.subspan(4 + static_cast<std::size_t>(length));
    }
    return !tiles.empty();
}

struct Mapping {
    std::array<unsigned, 3> refs{};
    unsigned slot = 0;
};

// All probability updates have already been applied by the guest. Only
// transform and prediction mode syntax remains in the inter header.
std::vector<std::uint8_t> InterHeader(const Picture& p, bool lossless) {
    BoolEncoder coder;
    const auto unchanged = [&](unsigned n) {
        while (n--) coder.Put(false, 252);
    };
    const unsigned tx = p[0x77];
    if (!lossless) {
        coder.Literal(std::min(tx, 3u), 2);
        if (tx >= 3) coder.Put(tx == 4);
        if (tx == 4) unchanged(12);
    }
    coder.Literal(0, 1 + std::min(tx, 3u));
    unchanged(3 + 21 + (p[0x79] == 4 ? 8 : 0) + 4);
    const bool compound = p[0x6d] != p[0x6e] || p[0x6d] != p[0x6f];
    const unsigned mode = compound ? p[0x7a] : 0;
    if (mode > 2) return {};
    if (compound) {
        coder.Put(mode != 0);
        if (mode) coder.Put(mode == 2);
    }
    if (mode == 2) unchanged(5);
    if (mode != 1) unchanged(10);
    if (mode != 0) unchanged(5);
    unchanged(36 + 48 + 65 + (p[0x78] ? 4 : 0)); // Y modes, partitions, motion vectors
    return coder.Finish();
}

std::expected<Keyframe, std::string_view> Assemble(
    const Picture& p, const Probabilities& table, std::span<const std::uint8_t> tiles,
    const Mapping* mapping) {
    const auto signed_byte = [&](unsigned offset) { return std::bit_cast<std::int8_t>(p[offset]); };
    const unsigned width = p[0x60] | p[0x61] << 8, height = p[0x62] | p[0x63] << 8;
    const unsigned cols = p[0x7e], rows = p[0x7f];
    const bool lossless = !p[0x72] && !p[0x73] && !p[0x74] && !p[0x75];
    const bool key = p[0x68] & 1;
    const bool intra = !key && (p[0x68] & 32);
    const bool inter = !key && !intra;
    if ((!key && !mapping) || !width || !height) return std::unexpected("invalid picture");
    if (inter && (p[0x79] > 4 || p[0x78] > 1)) return std::unexpected("invalid VP9 prediction");
    if (p[0x80]) return std::unexpected("segmentation unsupported");
    if (p[0x70] > 63 || p[0x71] > 7 || p[0x77] > 4 || (lossless && p[0x77]))
        return std::unexpected("invalid filter or transform");
    const unsigned sb = (width + 63) / 64;
    unsigned min_cols = 0, max_cols = 0;
    while ((64u << min_cols) < sb) ++min_cols;
    while ((sb >> (max_cols + 1)) >= 4) ++max_cols;
    if (cols < min_cols || cols > max_cols || rows > 2 || !ValidTiles(tiles, 1u << (cols + rows)))
        return std::unexpected("invalid tile layout");

    Bits bits;
    // On split inter frames the guest has already performed any resilient
    // reset. Retain the installed table, disable previous MVs separately,
    // and request counts without committing host backward adaptation.
    const bool resilient = !mapping && (p[0x68] & 8);
    bits.Write(0x80 | (!key << 2) | (!intra << 1) | resilient, 8);
    if (!key) {
        if (intra) bits.Write(1);
        bits.Write(0, 2);
    }
    if (!inter) {
        bits.Write(0x498342, 24);
        if (key) bits.Write(0, 4);
        else bits.Write(1u << mapping->slot, 8);
    } else {
        bits.Write(1u << mapping->slot, 8);
        for (unsigned i = 0; i < 3; ++i) {
            bits.Write(mapping->refs[i], 3);
            bits.Write(p[0x6d + i] != 0);
        }
        bits.Write(0, 3);  // explicit size, including scaled references
    }
    bits.Write(width - 1, 16);
    bits.Write(height - 1, 16);
    bits.Write(0);
    if (inter) {
        bits.Write(p[0x78]);
        const auto filter = p[0x79];
        bits.Write(filter == 4);
        if (filter != 4) bits.Write(filter, 2);
    }
    if (!resilient) bits.Write(mapping ? 0 : 3, 2);
    bits.Write(0, 2);
    bits.Write(p[0x70], 6);
    bits.Write(p[0x71], 3);
    bits.Write(p[0xe4] != 0);
    if (p[0xe4]) {
        bits.Write(1);
        for (unsigned i = 0; i < 6; ++i) {
            const int delta = signed_byte(0xe5 + i);
            if (std::abs(delta) > 63) return std::unexpected("invalid loop filter delta");
            // The default deltas for references 0, 2 and 3 are nonzero.
            const bool update = inter || delta || i == 0 || i == 2 || i == 3;
            bits.Write(update);
            if (update) bits.Signed(delta, 6);
        }
    }
    bits.Write(p[0x72], 8);
    for (const auto offset : {0x73, 0x75, 0x74}) {
        const int delta = signed_byte(offset);
        if (std::abs(delta) > 15) return std::unexpected("invalid quantizer delta");
        bits.Write(delta != 0);
        if (delta) bits.Signed(delta, 4);
    }
    bits.Write(0);  // no segmentation
    for (unsigned i = min_cols; i < max_cols; ++i) {
        bits.Write(i < cols);
        if (i == cols) break;
    }
    bits.Write(rows != 0);
    if (rows) bits.Write(rows == 2);
    const auto compressed = inter ? InterHeader(p, lossless) : Compressed(table, p[0x77], lossless);
    if (compressed.empty()) return std::unexpected("invalid VP9 probability");
    bits.Write(static_cast<unsigned>(compressed.size()), 16);
    const auto header_size = bits.bytes.size();
    bits.bytes.insert(bits.bytes.end(), compressed.begin(), compressed.end());
    bits.bytes.insert(bits.bytes.end(), tiles.begin(), tiles.end());
    return Keyframe{std::move(bits.bytes), header_size, compressed.size()};
}

// Generic libvpx uses process-wide one-time initialization without
// threading support. Only synchronization is shared, never decoder state.
std::mutex decoder_lock;

}  // namespace

std::expected<Keyframe, std::string_view> AssembleKeyframe(
    const Picture& p, const Probabilities& table, std::span<const std::uint8_t> tiles) {
    return Assemble(p, table, tiles, nullptr);
}

struct Session::State {
    vpx_codec_ctx_t ctx{};
    struct Slot {
        Surface surface{};
        std::uint64_t used = 0;
    };
    std::array<Slot, 8> slots{};
    std::uint64_t sequence = 0;

    ~State() {
        if (ctx.priv) vpx_codec_destroy(&ctx);
    }
};

Session::Session() : state_(std::make_unique<State>()) {}
Session::~Session() = default;

void Session::Unmap(std::uint64_t base, std::uint64_t size) {
    for (auto& slot : state_->slots) {
        if (slot.surface.y - base < size || slot.surface.uv - base < size) slot = {};
    }
}

std::expected<Frame, std::string_view> Session::DecodeTiles(
    const Picture& p, const Probabilities& probs, std::span<const std::uint8_t> tiles,
    const Surface& output, const std::array<Surface, 3>& references) {
    static_assert(Probabilities{}.size() == BIWA_VP9_PROBS);
    const bool key = p[0x68] & 1, inter = !(p[0x68] & 33);
    Mapping map;
    auto slots = state_->slots;
    if (key) slots = {};
    const auto sequence = state_->sequence + 1;
    if (inter) {
        for (unsigned i = 0; i < 3; ++i) {
            const auto found = std::ranges::find(slots, references[i], &State::Slot::surface);
            if (found == slots.end() || !found->used)
                return std::unexpected("unavailable VP9 reference surface");
            map.refs[i] = static_cast<unsigned>(found - slots.begin());
            found->used = sequence;
        }
    }
    // The SDK resolves ref_frame_idx/refresh_frame_flags into three inputs
    // and a destination. Alias repeated inputs and reuse overwritten surfaces.
    for (auto& slot : slots)
        if (slot.surface.y == output.y || slot.surface.uv == output.uv) slot = {};
    auto dest = std::ranges::min_element(slots, {}, &State::Slot::used);
    map.slot = static_cast<unsigned>(dest - slots.begin());
    *dest = {output, sequence};
    const auto packet = Assemble(p, probs, tiles, &map);
    if (!packet) return std::unexpected(packet.error());
    if (inter && !biwa_vp9_load(&state_->ctx, probs.data(), (p[0x68] & 30) == 16))
        return std::unexpected("uninitialized VP9 reference pool");
    auto result = DecodePacket(packet->packet, output.width, output.height);
    if (result) {
        state_->slots = slots;
        state_->sequence = sequence;
        result->display = false; // the guest controls presentation independently
    }
    return result;
}

std::expected<Frame, std::string_view> Session::DecodePacket(
    std::span<const std::uint8_t> packet, unsigned width, unsigned height) {
    if (!width || !height || width > 4096 || height > 4096 || (width | height) & 1 ||
        packet.empty() || packet.size() > 17 * 1024 * 1024 || (packet[0] & 0xf0) != 0x80)
        return std::unexpected("unsupported VP9 profile, dimensions or packet size");
    const std::lock_guard guard(decoder_lock);
    auto& ctx = state_->ctx;
    if (!ctx.priv) {
        const vpx_codec_dec_cfg_t config{1, width, height};
        if (vpx_codec_dec_init(&ctx, vpx_codec_vp9_dx(), &config, 0) != VPX_CODEC_OK)
            return std::unexpected("libvpx initialization failed");
    }
    // libvpx owns all eight reference slots and four entropy contexts for
    // complete VP9 packets, including reset, refresh and show-existing syntax.
    if (vpx_codec_decode(&ctx, packet.data(), static_cast<unsigned>(packet.size()), nullptr, 0) != VPX_CODEC_OK) {
        state_ = std::make_unique<State>();
        return std::unexpected("libvpx rejected VP9 frame");
    }
    vpx_codec_iter_t it = nullptr;
    const auto* image = vpx_codec_get_frame(&ctx, &it);
    Frame frame;
    frame.display = image != nullptr;
    vpx_image_t hidden{};
    if (!image && biwa_vp9_surface(&ctx, &hidden)) image = &hidden;
    if (!image || image->fmt != VPX_IMG_FMT_I420 || image->d_w != width || image->d_h != height) {
        state_ = std::make_unique<State>();
        return std::unexpected("unexpected VP9 decoder output");
    }
    static_assert(frame.counts.size() == BIWA_VP9_COUNTS);
    biwa_vp9_counts(&ctx, frame.counts.data());
    // Convert I420 to tightly packed NV12. Plane strides include decoder
    // borders, so copy only the visible rectangle of each plane.
    auto& result = frame.pixels;
    result.resize(width * height * 3 / 2);
    for (unsigned y = 0; y < height; ++y) {
        std::copy_n(image->planes[0] + y * image->stride[0], width, result.data() + y * width);
    }
    for (unsigned y = 0; y < height / 2; ++y) {
        const auto* u = image->planes[1] + y * image->stride[1];
        const auto* v = image->planes[2] + y * image->stride[2];
        auto* uv = result.data() + (height + y) * width;
        for (unsigned x = 0; x < width / 2; ++x) {
            uv[2 * x] = u[x];
            uv[2 * x + 1] = v[x];
        }
    }
    return frame;
}

std::expected<std::vector<std::uint8_t>, std::string_view> DecodeKeyframe(
    std::span<const std::uint8_t> packet, unsigned width, unsigned height) {
    if (packet.empty() || (packet[0] & 0x0c)) return std::unexpected("expected VP9 keyframe");
    auto frame = Session{}.DecodePacket(packet, width, height);
    if (!frame) return std::unexpected(frame.error());
    return std::move(frame->pixels);
}

}  // namespace biwa::graphics::vp9
