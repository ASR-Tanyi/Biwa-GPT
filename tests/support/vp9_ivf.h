// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <vector>

#include "biwa/core/hex.h"
#include "biwa/core/sha256.h"
#include "../../src/graphics/src/vp9.h"

namespace biwa::test {

// IVF muxers may combine invisible pictures with the next displayed one.
// Check the entire trailing index before passing any picture to the decoder.
constexpr unsigned PictureLengths(std::span<const std::uint8_t> packet, std::array<std::size_t, 8>& lengths) {
    if (packet.empty()) return 0;
    const unsigned marker = packet.back();
    if ((marker & 0xe0) != 0xc0) {
        lengths[0] = packet.size();
        return 1;
    }
    const unsigned count = (marker & 7) + 1;
    const unsigned bytes = ((marker >> 3) & 3) + 1;
    const unsigned index = 2 + count * bytes;
    if (packet.size() <= index || packet[packet.size() - index] != marker) return 0;
    auto remaining = packet.size() - index;
    auto cursor = remaining + 1;
    for (unsigned i = 0; i < count; ++i) {
        std::size_t size = 0;
        for (unsigned j = 0; j < bytes; ++j) size |= std::size_t{packet[cursor++]} << (8 * j);
        if (!size || size > remaining) return 0;
        lengths[i] = size;
        remaining -= size;
    }
    return remaining == 0 ? count : 0;
}

static_assert([] {
    std::array<std::size_t, 8> lengths{};
    std::array<std::uint8_t, 9> packet{1, 2, 3, 0xc9, 1, 0, 2, 0, 0xc9};
    if (PictureLengths(packet, lengths) != 2 || lengths[0] != 1 || lengths[1] != 2) return false;
    packet[7] = 1;
    return !PictureLengths(packet, lengths) && !PictureLengths(std::span(packet).last(5), lengths);
}());

// Optional local differential check for constant-size VP9 streams.
inline int HashVp9Stream(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::array<unsigned char, 32> header{};
    const auto read = [&](auto& buffer, std::size_t size) {
        return bool(input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size)));
    };
    const auto u16 = [&](unsigned offset) {
        return unsigned(header[offset]) | (unsigned(header[offset + 1]) << 8);
    };
    if (!read(header, 32) || std::memcmp(header.data(), "DKIF", 4) || u16(4) != 0 || u16(6) != 32 ||
        std::memcmp(header.data() + 8, "VP90", 4)) {
        std::cerr << "Expected a VP9 IVF file with a 32-byte header\n";
        return 1;
    }
    const unsigned width = u16(12), height = u16(14);
    biwa::graphics::vp9::Session decoder;
    std::vector<std::uint8_t> packet;
    std::size_t pictures = 0, displayed = 0;
    while (input.peek() != std::char_traits<char>::eof()) {
        if (!read(header, 12)) {
            std::cerr << "Truncated IVF record header\n";
            return 1;
        }
        const unsigned size = u16(0) | (u16(2) << 16);
        if (!size || size > 17 * 1024 * 1024) {
            std::cerr << "Invalid IVF record size\n";
            return 1;
        }
        packet.resize(size);
        if (!read(packet, size)) {
            std::cerr << "Truncated IVF packet\n";
            return 1;
        }
        std::array<std::size_t, 8> lengths{};
        const auto count = PictureLengths(packet, lengths);
        if (!count) {
            std::cerr << "Invalid VP9 superframe index\n";
            return 1;
        }
        auto data = std::span<const std::uint8_t>(packet);
        for (unsigned i = 0; i < count; ++i) {
            ++pictures;
            const auto frame = decoder.DecodePacket(data.first(lengths[i]), width, height);
            if (!frame) {
                std::cerr << "VP9 picture " << pictures << " failed: " << frame.error() << '\n';
                return 1;
            }
            if (frame->display) {
                std::cout << ToHex(Sha256Of(std::as_bytes(std::span(frame->pixels)))) << '\n';
                ++displayed;
            }
            data = data.subspan(lengths[i]);
        }
    }
    std::cerr << "VP9 pictures=" << pictures << " displayed=" << displayed << " hidden=" << pictures - displayed << '\n';
    return input.eof() && !input.bad() && displayed && std::cout.flush() ? 0 : 1;
}

}  // namespace biwa::test
