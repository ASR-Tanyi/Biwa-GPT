// SPDX-License-Identifier: GPL-3.0-or-later

#include "shared_fonts.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <span>
#include <string_view>

#include "biwa/core/file.h"

namespace biwa::runtime {
namespace {

constexpr unsigned char kDefaultSans[] = {
#embed "../../../third_party/shared_fonts/BiwaSharedSans.ttf"
};
constexpr unsigned char kDefaultSymbols[] = {
#embed "../../../third_party/shared_fonts/NotoSansSymbols2-Regular.ttf"
};
static_assert(sizeof(kDefaultSans) > 12 && sizeof(kDefaultSymbols) > 12);

constexpr std::array<std::string_view, kSharedFontCount> kFontNames{
    "standard", "chinese-simplified", "chinese-simplified-extended", "chinese-traditional", "korean",
    "nintendo-extended",
};
constexpr std::uint32_t kDecodedMagic = 0x18029a7f;
constexpr std::uint32_t kWordKey = 0x06186249;
constexpr std::size_t kHeaderSize = 8;

using FontBytes = std::array<std::span<const std::byte>, kSharedFontCount>;

FontBytes DefaultFaces() {
    FontBytes fonts;
    fonts.fill(std::as_bytes(std::span(kDefaultSans)));
    fonts.back() = std::as_bytes(std::span(kDefaultSymbols));
    return fonts;
}

std::uint32_t AlignFont(std::uint32_t offset) { return (offset + 3) & ~3u; }

std::uint32_t Word(std::span<const std::byte> data, std::size_t offset) {
    std::uint32_t word;
    std::memcpy(&word, data.data() + offset, sizeof(word));
    return word;
}

bool IsTrueType(std::span<const std::byte> bytes) {
    if (bytes.size() < 12 || Word(bytes, 0) != 0x00000100) {
        return false;
    }
    const auto tables = std::byteswap(Word(bytes, 4)) >> 16;
    if (tables == 0 || tables > (bytes.size() - 12) / 16) {
        return false;
    }
    for (std::uint32_t table = 0; table < tables; ++table) {
        const auto record = 12 + 16 * table;
        const auto offset = std::byteswap(Word(bytes, record + 8));
        const auto size = std::byteswap(Word(bytes, record + 12));
        if (offset > bytes.size() || size > bytes.size() - offset) {
            return false;
        }
    }
    return true;
}

std::span<const std::byte> DecodeFace(std::span<std::byte> bytes) {
    if (bytes.size() >= kHeaderSize) {
        if (Word(bytes, 0) == (kDecodedMagic ^ kWordKey) && bytes.size() % 4 == 0) {
            for (std::size_t i = 0; i < bytes.size(); i += 4) {
                const auto decoded = Word(bytes, i) ^ kWordKey;
                std::memcpy(bytes.data() + i, &decoded, sizeof(decoded));
            }
        }
        if (Word(bytes, 0) == kDecodedMagic) {
            const auto size = std::byteswap(Word(bytes, 4) ^ kWordKey);
            bytes = bytes.subspan(kHeaderSize);
            if (size > bytes.size() || bytes.size() - size >= 4) {
                return {};
            }
            bytes = bytes.first(size);
        }
    }
    return IsTrueType(bytes) ? std::span<const std::byte>(bytes) : std::span<const std::byte>{};
}

Result<SharedFonts> Pack(const FontBytes& fonts) {
    SharedFonts result;
    std::uint32_t end = 0;
    for (std::size_t i = 0; i < fonts.size(); ++i) {
        const auto start = AlignFont(end);
        if (start + kHeaderSize + fonts[i].size() > kFontSharedMemorySize) {
            return Fail(Errc::kInvalidArgument, "the six shared fonts exceed the 17 MiB font mapping");
        }
        const auto size = static_cast<std::uint32_t>(fonts[i].size());
        result.entries[i] = {static_cast<std::uint32_t>(start + kHeaderSize), size};
        end = result.entries[i].offset + size;
    }
    result.image.resize(end);
    for (std::size_t i = 0; i < fonts.size(); ++i) {
        const auto [offset, size] = result.entries[i];
        const std::uint32_t header[]{kDecodedMagic, std::byteswap(size) ^ kWordKey};
        std::memcpy(result.image.data() + offset - kHeaderSize, header, sizeof(header));
        std::ranges::copy(fonts[i], result.image.begin() + offset);
    }
    return result;
}

static_assert(5 * ((sizeof(kDefaultSans) + 3) & ~std::size_t{3}) + sizeof(kDefaultSymbols) +
              kSharedFontCount * kHeaderSize <= kFontSharedMemorySize);

}  // namespace

const SharedFonts& DefaultSharedFonts() {
    static const SharedFonts fonts = Pack(DefaultFaces()).value();
    return fonts;
}

Result<std::unique_ptr<const SharedFonts>> ReadSharedFontOverrides(const std::filesystem::path& directory) {
    if (directory.empty()) {
        return nullptr;
    }
    auto faces = DefaultFaces();
    std::array<std::vector<std::byte>, kSharedFontCount> owned;
    bool overridden = false;
    for (std::size_t i = 0; i < kFontNames.size(); ++i) {
        for (auto extension : {".ttf", ".bfttf"}) {
            auto path = directory / kFontNames[i];
            path += extension;
            auto file = InputFile::Open(path);
            if (!file) {
                if (file.error().code() == Errc::kNotFound) {
                    continue;
                }
                return std::unexpected(std::move(file).error());
            }
            if (file->Size() > kFontSharedMemorySize) {
                return Failf(Errc::kInvalidArgument, "shared font override too large: {}", path.string());
            }
            owned[i].resize(static_cast<std::size_t>(file->Size()));
            BIWA_RETURN_IF_ERROR(file->ReadAt(0, owned[i]));
            faces[i] = DecodeFace(owned[i]);
            if (faces[i].empty()) {
                return Failf(Errc::kCorrupt, "invalid TrueType or BFTTF shared font: {}", path.string());
            }
            overridden = true;
            break;
        }
    }
    if (!overridden) {
        return nullptr;
    }
    auto result = Pack(faces);
    if (!result) {
        return std::unexpected(std::move(result).error());
    }
    return std::make_unique<const SharedFonts>(std::move(*result));
}

}  // namespace biwa::runtime
