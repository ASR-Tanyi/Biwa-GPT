// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/module.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <span>
#include <string_view>
#include <utility>

#include "biwa/nx/storage.h"

namespace biwa::lift {
namespace {

// .dynamic tags.
constexpr std::uint64_t kDtNull = 0;
constexpr std::uint64_t kDtPltRelSz = 2;
constexpr std::uint64_t kDtHash = 4;
constexpr std::uint64_t kDtStrTab = 5;
constexpr std::uint64_t kDtSymTab = 6;
constexpr std::uint64_t kDtRela = 7;
constexpr std::uint64_t kDtRelaSz = 8;
constexpr std::uint64_t kDtRelaEnt = 9;
constexpr std::uint64_t kDtStrSz = 10;
constexpr std::uint64_t kDtSymEnt = 11;
constexpr std::uint64_t kDtInit = 12;
constexpr std::uint64_t kDtRelSz = 18;
constexpr std::uint64_t kDtPltRel = 20;
constexpr std::uint64_t kDtJmpRel = 23;
constexpr std::uint64_t kDtInitArray = 25;
constexpr std::uint64_t kDtInitArraySz = 27;
constexpr std::uint64_t kDtRelrSz = 35;
constexpr std::uint64_t kDtRelr = 36;
constexpr std::uint64_t kDtRelrEnt = 37;
constexpr std::uint64_t kDtGnuHash = 0x6FFFFEF5;

constexpr std::uint64_t kSymbolSize = 24;  // Elf64_Sym
constexpr std::uint64_t kRelaSize = 24;    // Elf64_Rela

using Tags = std::map<std::uint64_t, std::uint64_t>;

// The image with bounds-checked reads.
class Image {
   public:
    explicit Image(std::span<const std::byte> bytes) : bytes_(bytes) {}

    [[nodiscard]] bool Fits(std::uint64_t offset, std::uint64_t size) const {
        return nx::RangeFits(offset, size, bytes_.size());
    }

    // Reads a T at `offset`, which the caller has checked with Fits.
    template <class T>
    [[nodiscard]] T Load(std::uint64_t offset) const {
        T value{};
        std::memcpy(&value, bytes_.data() + offset, sizeof(T));
        return value;
    }

    [[nodiscard]] std::string_view Text(std::uint64_t offset, std::uint64_t size) const {
        return {reinterpret_cast<const char*>(bytes_.data() + offset), static_cast<std::size_t>(size)};
    }

   private:
    std::span<const std::byte> bytes_;
};

// The .dynamic entries up to DT_NULL, by tag (the first of each).
Result<Tags> ReadDynamic(const Image& image, std::uint64_t offset) {
    Tags tags;
    for (std::uint64_t at = offset;; at += 16) {
        if (!image.Fits(at, 16)) {
            return Fail(Errc::kCorrupt, "the dynamic section runs past the image");
        }
        const auto tag = image.Load<std::uint64_t>(at);
        if (tag == kDtNull) {
            return tags;
        }
        tags.emplace(tag, image.Load<std::uint64_t>(at + 8));
    }
}

std::uint64_t Tag(const Tags& tags, std::uint64_t tag) {
    const auto it = tags.find(tag);
    return it == tags.end() ? 0 : it->second;
}

// A table the dynamic section points to: address and size tags, the entry size it must have.
// Empty when the address tag is absent.
Result<Range> Table(const Image& image, const Tags& tags, std::uint64_t address_tag, std::uint64_t size_tag,
                    std::uint64_t entry_tag, std::uint64_t entry_size, std::string_view what) {
    if (!tags.contains(address_tag)) {
        return Range{};
    }
    const std::uint64_t address = Tag(tags, address_tag);
    const std::uint64_t size = Tag(tags, size_tag);
    if (!image.Fits(address, size) || size % entry_size != 0) {
        return Failf(Errc::kCorrupt, "the {} table ({:#x} bytes at {:#x}) does not fit", what, size, address);
    }
    if (entry_tag != kDtNull && tags.contains(entry_tag) && Tag(tags, entry_tag) != entry_size) {
        return Failf(Errc::kCorrupt, "the {} entries are {} bytes, not {}", what, Tag(tags, entry_tag), entry_size);
    }
    return Range{address, address + size};
}

Status ReadInitializers(const Image& image, const Tags& tags, Module& module) {
    if (const auto init = tags.find(kDtInit); init != tags.end()) {
        const auto offset = init->second;
        if (offset % 4 != 0 || !module.text.Contains(offset) || module.text.end - offset < 4) {
            return Failf(Errc::kCorrupt, "DT_INIT at {:#x} is outside aligned .text", offset);
        }
        module.init = offset;
    }

    if (tags.contains(kDtInitArray) != tags.contains(kDtInitArraySz)) {
        return Fail(Errc::kCorrupt, "DT_INIT_ARRAY and DT_INIT_ARRAYSZ must be paired");
    }
    const auto array = Table(image, tags, kDtInitArray, kDtInitArraySz, kDtNull, sizeof(std::uint64_t), "DT_INIT_ARRAY");
    if (!array) {
        return std::unexpected(array.error());
    }
    if (array->Size() != 0) {
        const auto in_segment = [&](Range segment) {
            return segment.Contains(array->begin) && array->end <= segment.end;
        };
        if (array->begin % alignof(std::uint64_t) != 0 ||
            (!in_segment(module.text) && !in_segment(module.rodata) && !in_segment(module.data))) {
            return Fail(Errc::kCorrupt, "DT_INIT_ARRAY must fit in an aligned file-backed segment");
        }
    }
    module.init_array = *array;
    return {};
}

// The number of dynamic symbols, from DT_HASH's chain count, the highest index DT_GNU_HASH
// reaches, or (with neither) the distance from .dynsym to .dynstr.
Result<std::uint64_t> SymbolCount(const Image& image, const Tags& tags) {
    if (tags.contains(kDtHash)) {
        const std::uint64_t hash = Tag(tags, kDtHash);
        if (!image.Fits(hash, 8)) {
            return Fail(Errc::kCorrupt, "DT_HASH is outside the image");
        }
        return image.Load<std::uint32_t>(hash + 4);
    }
    if (tags.contains(kDtGnuHash)) {
        const std::uint64_t hash = Tag(tags, kDtGnuHash);
        if (!image.Fits(hash, 16)) {
            return Fail(Errc::kCorrupt, "DT_GNU_HASH is outside the image");
        }
        const std::uint64_t buckets_count = image.Load<std::uint32_t>(hash);
        const std::uint64_t first = image.Load<std::uint32_t>(hash + 4);
        const std::uint64_t buckets = hash + 16 + std::uint64_t{8} * image.Load<std::uint32_t>(hash + 8);
        const std::uint64_t chains = buckets + 4 * buckets_count;
        if (!image.Fits(buckets, 4 * buckets_count)) {
            return Fail(Errc::kCorrupt, "DT_GNU_HASH's buckets are outside the image");
        }
        std::uint64_t count = first;
        for (std::uint64_t b = 0; b < buckets_count; ++b) {
            std::uint64_t index = image.Load<std::uint32_t>(buckets + 4 * b);
            if (index == 0) {
                continue;  // an empty bucket
            }
            if (index < first) {
                return Fail(Errc::kCorrupt, "DT_GNU_HASH has a bucket below its first symbol");
            }
            // The chain ends at the entry whose low bit is set.
            for (;; ++index) {
                const std::uint64_t at = chains + 4 * (index - first);
                if (!image.Fits(at, 4)) {
                    return Fail(Errc::kCorrupt, "DT_GNU_HASH's chains run past the image");
                }
                if ((image.Load<std::uint32_t>(at) & 1) != 0) {
                    break;
                }
            }
            count = std::max(count, index + 1);
        }
        return count;
    }
    const std::uint64_t symtab = Tag(tags, kDtSymTab);
    const std::uint64_t strtab = Tag(tags, kDtStrTab);
    if (strtab <= symtab) {
        return Fail(Errc::kCorrupt, "no hash table gives the number of dynamic symbols");
    }
    return (strtab - symtab) / kSymbolSize;
}

Result<std::vector<Symbol>> ReadSymbols(const Image& image, const Tags& tags) {
    if (!tags.contains(kDtSymTab) || !tags.contains(kDtStrTab)) {
        return Fail(Errc::kCorrupt, "the dynamic section has no symbol or string table");
    }
    if (tags.contains(kDtSymEnt) && Tag(tags, kDtSymEnt) != kSymbolSize) {
        return Failf(Errc::kCorrupt, "the symbols are {} bytes, not {}", Tag(tags, kDtSymEnt), kSymbolSize);
    }
    const std::uint64_t strings = Tag(tags, kDtStrTab);
    const std::uint64_t strings_size = Tag(tags, kDtStrSz);
    if (!image.Fits(strings, strings_size)) {
        return Fail(Errc::kCorrupt, "the dynamic string table does not fit");
    }
    const std::string_view all_names = image.Text(strings, strings_size);
    const auto count = SymbolCount(image, tags);
    if (!count) {
        return std::unexpected(count.error());
    }
    const std::uint64_t symtab = Tag(tags, kDtSymTab);
    if (*count > (std::uint64_t{1} << 32) || !image.Fits(symtab, *count * kSymbolSize)) {
        return Failf(Errc::kCorrupt, "{} dynamic symbols do not fit", *count);
    }
    std::vector<Symbol> symbols(*count);
    for (std::uint64_t i = 0; i < *count; ++i) {
        const std::uint64_t at = symtab + i * kSymbolSize;
        const auto name = image.Load<std::uint32_t>(at);
        const std::size_t end = all_names.find('\0', name);
        if (name >= all_names.size() || end == std::string_view::npos) {
            return Failf(Errc::kCorrupt, "symbol {}'s name is outside the string table", i);
        }
        Symbol& symbol = symbols[i];
        symbol.name = all_names.substr(name, end - name);
        const auto info = image.Load<std::uint8_t>(at + 4);
        symbol.type = info & 0xF;
        symbol.binding = info >> 4;
        symbol.visibility = image.Load<std::uint8_t>(at + 5) & 3;
        symbol.section = image.Load<std::uint16_t>(at + 6);
        symbol.defined = symbol.section != 0;  // SHN_UNDEF
        symbol.value = image.Load<std::uint64_t>(at + 8);
        symbol.size = image.Load<std::uint64_t>(at + 16);
    }
    return symbols;
}

// Appends the RELA entries in `table`; their places must lie in the module's memory.
Status ReadRela(const Image& image, Range table, std::uint64_t memory_end, std::size_t symbol_count,
                std::vector<Relocation>& out) {
    for (std::uint64_t at = table.begin; at < table.end; at += kRelaSize) {
        const auto info = image.Load<std::uint64_t>(at + 8);
        const Relocation relocation{
            .offset = image.Load<std::uint64_t>(at),
            .type = static_cast<std::uint32_t>(info),
            .symbol = static_cast<std::uint32_t>(info >> 32),
            .addend = image.Load<std::int64_t>(at + 16),
        };
        if (!nx::RangeFits(relocation.offset, 8, memory_end) || (info >> 32) >= symbol_count) {
            return Failf(Errc::kCorrupt, "the relocation at {:#x} is out of range", at);
        }
        out.push_back(relocation);
    }
    return {};
}

// Appends the RELR entries in `table` as R_AARCH64_RELATIVE, each addend read from its place.
Status ReadRelr(const Image& image, Range table, std::vector<Relocation>& out) {
    std::uint64_t where = 0;
    const auto add = [&](std::uint64_t place) -> Status {
        if (!image.Fits(place, 8)) {
            return Failf(Errc::kCorrupt, "a RELR relocation at {:#x} is outside the image", place);
        }
        out.push_back({.offset = place, .type = kRelocRelative, .addend = image.Load<std::int64_t>(place)});
        return {};
    };
    for (std::uint64_t at = table.begin; at < table.end; at += 8) {
        const auto entry = image.Load<std::uint64_t>(at);
        if ((entry & 1) == 0) {  // an address
            BIWA_RETURN_IF_ERROR(add(entry));
            where = entry + 8;
            continue;
        }
        for (std::uint64_t bit = 1; bit < 64; ++bit) {  // a bitmap of the next 63 places
            if (((entry >> bit) & 1) != 0) {
                BIWA_RETURN_IF_ERROR(add(where + (bit - 1) * 8));
            }
        }
        where += std::uint64_t{63} * 8;
    }
    return {};
}

Status ReadRelocations(const Image& image, const Tags& tags, std::uint64_t memory_end, Module& module) {
    if (Tag(tags, kDtRelSz) != 0) {
        return Fail(Errc::kUnsupported, "REL relocations (AArch64 modules use RELA)");
    }
    const auto rela = Table(image, tags, kDtRela, kDtRelaSz, kDtRelaEnt, kRelaSize, "RELA");
    const auto relr = Table(image, tags, kDtRelr, kDtRelrSz, kDtRelrEnt, 8, "RELR");
    const auto plt = Table(image, tags, kDtJmpRel, kDtPltRelSz, kDtNull, kRelaSize, "PLT relocation");
    if (!rela || !relr || !plt) {
        return std::unexpected(!rela ? rela.error() : !relr ? relr.error() : plt.error());
    }
    if (plt->Size() != 0 && Tag(tags, kDtPltRel) != kDtRela) {
        return Fail(Errc::kUnsupported, "PLT relocations that are not RELA");
    }
    BIWA_RETURN_IF_ERROR(ReadRela(image, *rela, memory_end, module.symbols.size(), module.relocations));
    BIWA_RETURN_IF_ERROR(ReadRelr(image, *relr, module.relocations));
    return ReadRela(image, *plt, memory_end, module.symbols.size(), module.relocations);
}

// DWARF pointer encodings (DW_EH_PE_*): the low four bits give the format, the next three what
// the value is relative to; 0x80 marks a pointer to the value.
constexpr std::uint8_t kPointerOmit = 0xFF;
constexpr std::uint8_t kPointerPcRelative = 0x10;
constexpr std::uint8_t kPointerDataRelative = 0x30;
constexpr std::uint8_t kPointerIndirect = 0x80;

// Whether the cursor below reads pointers in `encoding`: absolute or pc-relative (and, for
// .eh_frame_hdr, relative to it), not indirect.
bool Supported(std::uint8_t encoding, bool header) {
    if (encoding == kPointerOmit) {
        return true;
    }
    const unsigned format = encoding & 0x0Fu;
    const unsigned relative_to = encoding & 0xF0u;
    return (format <= 4 || (format >= 9 && format <= 12)) &&
           (relative_to == 0 || relative_to == kPointerPcRelative || (header && relative_to == kPointerDataRelative));
}

// Reads the variable-length fields of .eh_frame and .eh_frame_hdr up to `end`. A read that does
// not fit, or an encoding it does not know, makes the cursor fail; the caller checks once.
class Cursor {
   public:
    Cursor(const Image& image, std::uint64_t at, std::uint64_t end) : image_(image), at_(at), end_(end) {}

    [[nodiscard]] std::uint64_t at() const { return at_; }
    [[nodiscard]] bool failed() const { return failed_; }

    template <class T>
    T Fixed() {
        if (failed_ || at_ > end_ || end_ - at_ < sizeof(T) || !image_.Fits(at_, sizeof(T))) {
            failed_ = true;
            return 0;
        }
        const T value = image_.Load<T>(at_);
        at_ += sizeof(T);
        return value;
    }

    std::uint64_t Uleb() {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const auto byte = Fixed<std::uint8_t>();
            if (shift == 63 && byte > 1) {
                break;
            }
            value |= std::uint64_t{byte & 0x7Fu} << shift;
            if ((byte & 0x80) == 0) {
                return value;
            }
        }
        failed_ = true;
        return 0;
    }

    std::int64_t Sleb() {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const auto byte = Fixed<std::uint8_t>();
            if (shift == 63 && byte != 0 && byte != 0x7f) {
                break;
            }
            value |= std::uint64_t{byte & 0x7Fu} << shift;
            if ((byte & 0x80) == 0) {
                if (shift + 7 < 64 && (byte & 0x40) != 0) {
                    value |= ~std::uint64_t{0} << (shift + 7);  // sign-extend
                }
                return static_cast<std::int64_t>(value);
            }
        }
        failed_ = true;
        return 0;
    }

    std::string_view CString() {
        const std::uint64_t start = at_;
        while (!failed_ && Fixed<std::uint8_t>() != 0) {
        }
        return failed_ ? std::string_view() : image_.Text(start, at_ - 1 - start);
    }

    // A pointer in `encoding`; pc-relative values count from the field, data-relative ones from
    // `data_base`. As in the unwinder, a stored zero stays zero. The indirect bit is left to the
    // caller (the result is then where the pointer is stored).
    std::uint64_t Pointer(std::uint8_t encoding, std::uint64_t data_base) {
        if (encoding == kPointerOmit) {
            return 0;
        }
        const std::uint64_t field = at_;
        std::uint64_t value = 0;
        switch (encoding & 0x0F) {
            case 0x00:  // absolute, 8 bytes
            case 0x04:
                value = Fixed<std::uint64_t>();
                break;
            case 0x01:
                value = Uleb();
                break;
            case 0x02:
                value = Fixed<std::uint16_t>();
                break;
            case 0x03:
                value = Fixed<std::uint32_t>();
                break;
            case 0x09:
                value = static_cast<std::uint64_t>(Sleb());
                break;
            case 0x0A:
                value = static_cast<std::uint64_t>(std::int64_t{Fixed<std::int16_t>()});
                break;
            case 0x0B:
                value = static_cast<std::uint64_t>(std::int64_t{Fixed<std::int32_t>()});
                break;
            case 0x0C:
                value = Fixed<std::uint64_t>();
                break;
            default:
                failed_ = true;
                return 0;
        }
        if (value == 0) {
            return 0;
        }
        switch (encoding & 0x70) {
            case 0x00:
                return value;
            case kPointerPcRelative:
                return value + field;
            case kPointerDataRelative:
                return value + data_base;
            default:  // text-, function-relative or aligned (Supported rules them out)
                failed_ = true;
                return 0;
        }
    }

    void Seek(std::uint64_t at) { at_ = at; }

   private:
    const Image& image_;
    std::uint64_t at_;
    std::uint64_t end_;
    bool failed_ = false;
};

// What an FDE needs from its CIE: how its pointers are encoded.
struct Cie {
    std::uint8_t fde_encoding = 0;  // absolute unless 'R' says otherwise
    std::uint8_t lsda_encoding = kPointerOmit;
    bool augmented = false;  // 'z': FDEs carry augmentation data
};

// The [start, end) of the .eh_frame entry (CIE or FDE) at `at`, after its length field.
Result<Range> EntryBody(const Image& image, std::uint64_t at) {
    if (!image.Fits(at, 4)) {
        return Failf(Errc::kCorrupt, ".eh_frame entry at {:#x} is outside the image", at);
    }
    const auto length = image.Load<std::uint32_t>(at);
    if (length == 0xFFFFFFFF) {
        return Failf(Errc::kUnsupported, ".eh_frame entry at {:#x} is in the 64-bit format", at);
    }
    if (length < 4 || !image.Fits(at + 4, length)) {
        return Failf(Errc::kCorrupt, ".eh_frame entry at {:#x} does not fit", at);
    }
    return Range{at + 4, at + 4 + length};
}

Result<Cie> ReadCie(const Image& image, std::uint64_t at) {
    const auto body = EntryBody(image, at);
    if (!body) {
        return std::unexpected(body.error());
    }
    Cursor cursor(image, body->begin, body->end);
    Cie cie;
    const auto id = cursor.Fixed<std::uint32_t>();
    const auto version = cursor.Fixed<std::uint8_t>();
    const std::string_view augmentation = cursor.CString();
    if (id != 0 || (version != 1 && version != 3)) {
        return Failf(Errc::kCorrupt, "no CIE (version 1 or 3) at {:#x}", at);
    }
    cursor.Uleb();  // code alignment
    cursor.Sleb();  // data alignment
    if (version == 1) {
        cursor.Fixed<std::uint8_t>();  // return address register
    } else {
        cursor.Uleb();
    }
    if (!augmentation.empty() && augmentation.front() != 'z') {
        return Failf(Errc::kUnsupported, "the CIE at {:#x} has augmentation \"{}\"", at, augmentation);
    }
    if (augmentation.starts_with('z')) {
        cie.augmented = true;
        const std::uint64_t length = cursor.Uleb();
        const std::uint64_t data_end = cursor.at() + length;
        for (const char c : augmentation.substr(1)) {
            if (c == 'R') {
                cie.fde_encoding = cursor.Fixed<std::uint8_t>();
            } else if (c == 'L') {
                cie.lsda_encoding = cursor.Fixed<std::uint8_t>();
            } else if (c == 'P') {
                cursor.Pointer(static_cast<std::uint8_t>(cursor.Fixed<std::uint8_t>() & ~kPointerIndirect),
                               0);  // personality
            } else if (c != 'S' && c != 'B' && c != 'G') {
                break;  // unknown: the rest of the data is skipped by its length
            }
        }
        cursor.Seek(data_end);
    }
    if (cursor.failed() || cursor.at() > body->end) {
        return Failf(Errc::kCorrupt, "the CIE at {:#x} is malformed", at);
    }
    if (!Supported(cie.fde_encoding, false) || !Supported(cie.lsda_encoding, false)) {
        return Failf(Errc::kUnsupported, "the CIE at {:#x} uses pointer encodings {:#x} and {:#x}", at,
                     cie.fde_encoding, cie.lsda_encoding);
    }
    return cie;
}

Result<Fde> ReadFde(const Image& image, std::uint64_t at, std::map<std::uint64_t, Cie>& cies) {
    const auto body = EntryBody(image, at);
    if (!body) {
        return std::unexpected(body.error());
    }
    Cursor cursor(image, body->begin, body->end);
    const std::uint64_t cie_pointer = cursor.Fixed<std::uint32_t>();
    if (cie_pointer == 0 || cie_pointer > body->begin) {
        return Failf(Errc::kCorrupt, "no FDE at {:#x}", at);
    }
    const std::uint64_t cie_at = body->begin - cie_pointer;
    auto cie = cies.find(cie_at);
    if (cie == cies.end()) {
        const auto read = ReadCie(image, cie_at);
        if (!read) {
            return std::unexpected(read.error());
        }
        cie = cies.emplace(cie_at, *read).first;
    }
    Fde fde;
    fde.begin = cursor.Pointer(cie->second.fde_encoding, 0);
    fde.size = cursor.Pointer(cie->second.fde_encoding & 0x0F, 0);
    if (cie->second.augmented) {
        const std::uint64_t length = cursor.Uleb();
        if (length != 0 && cie->second.lsda_encoding != kPointerOmit) {
            fde.lsda = cursor.Pointer(cie->second.lsda_encoding, 0);
        }
    }
    if (cursor.failed() || cursor.at() > body->end) {
        return Failf(Errc::kCorrupt, "the FDE at {:#x} is malformed", at);
    }
    return fde;
}

// The FDEs .eh_frame_hdr's search table lists (version 1; the pointer to .eh_frame and the count
// come first, then pairs of function start and FDE address, sorted).
Result<std::vector<Fde>> ReadFdes(const Image& image, Range header, Range text) {
    std::vector<Fde> fdes;
    if (header.Size() == 0) {
        return fdes;
    }
    Cursor cursor(image, header.begin, header.end);
    const auto version = cursor.Fixed<std::uint8_t>();
    const auto frame_encoding = cursor.Fixed<std::uint8_t>();
    const auto count_encoding = cursor.Fixed<std::uint8_t>();
    const auto table_encoding = cursor.Fixed<std::uint8_t>();
    if (version != 1 || cursor.failed()) {
        return Fail(Errc::kCorrupt, ".eh_frame_hdr is not version 1");
    }
    if (count_encoding == kPointerOmit || table_encoding == kPointerOmit) {
        return Fail(Errc::kUnsupported, ".eh_frame_hdr has no search table");
    }
    if (!Supported(frame_encoding, true) || !Supported(count_encoding, true) || !Supported(table_encoding, true)) {
        return Fail(Errc::kUnsupported, ".eh_frame_hdr uses a pointer encoding Biwa does not read");
    }
    cursor.Pointer(frame_encoding, header.begin);
    const std::uint64_t count = cursor.Pointer(count_encoding, header.begin);
    if (cursor.failed() || count > header.Size()) {
        return Fail(Errc::kCorrupt, ".eh_frame_hdr's FDE count is malformed");
    }
    std::map<std::uint64_t, Cie> cies;
    fdes.reserve(count);
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t begin = cursor.Pointer(table_encoding, header.begin);
        const std::uint64_t at = cursor.Pointer(table_encoding, header.begin);
        if (cursor.failed()) {
            return Fail(Errc::kCorrupt, ".eh_frame_hdr's search table runs past its end");
        }
        auto fde = ReadFde(image, at, cies);
        if (!fde) {
            return std::unexpected(std::move(fde).error());
        }
        if (fde->begin != begin || !text.Contains(begin) || fde->size > text.end - begin ||
            (!fdes.empty() && begin <= fdes.back().begin)) {
            return Failf(Errc::kCorrupt, "the FDE at {:#x} ({:#x}, {:#x} bytes) does not match .eh_frame_hdr", at,
                         fde->begin, fde->size);
        }
        fdes.push_back(*fde);
    }
    return fdes;
}

Status ReadLandingPads(const Image& image, Module& module) {
    const std::array segments{module.rodata, module.data, module.text};
    for (const auto& fde : module.fdes) {
        if (fde.lsda == 0) {
            continue;
        }
        const auto segment = std::ranges::find_if(segments, [&](Range range) { return range.Contains(fde.lsda); });
        if (segment == segments.end()) {
            return Failf(Errc::kCorrupt, "LSDA at {:#x} is outside the NSO segments", fde.lsda);
        }
        Cursor header(image, fde.lsda, segment->end);
        const auto pad_encoding = header.Fixed<std::uint8_t>();
        if (!Supported(pad_encoding, false)) {
            return Failf(Errc::kUnsupported, "unsupported LSDA landing-pad encoding at {:#x}", fde.lsda);
        }
        const auto pad_base = pad_encoding == kPointerOmit ? fde.begin : header.Pointer(pad_encoding, 0);
        const auto type_encoding = header.Fixed<std::uint8_t>();
        auto table_limit = segment->end;
        if (type_encoding != kPointerOmit) {
            // The type table pointer can use indirect encodings. We only need its boundary.
            const auto type_offset = header.Uleb();
            if (header.failed() || type_offset > segment->end - header.at()) {
                return Failf(Errc::kCorrupt, "LSDA type table at {:#x} exceeds its segment", fde.lsda);
            }
            table_limit = header.at() + type_offset;
        }
        const auto call_encoding = header.Fixed<std::uint8_t>();
        if ((call_encoding & 0xf0) != 0 || !Supported(call_encoding, false)) {
            return Failf(Errc::kUnsupported, "unsupported LSDA call-site encoding at {:#x}", fde.lsda);
        }
        const auto size = header.Uleb();
        if (header.failed() || header.at() > table_limit || size > table_limit - header.at()) {
            return Failf(Errc::kCorrupt, "LSDA call-site table at {:#x} exceeds its bounds", fde.lsda);
        }
        const auto end = header.at() + size;
        Cursor calls(image, header.at(), end);
        while (calls.at() < end) {
            const auto start = calls.Pointer(call_encoding, 0);
            const auto length = calls.Pointer(call_encoding, 0);
            const auto landing = calls.Pointer(call_encoding, 0);
            calls.Uleb();  // action record, interpreted by the guest personality routine
            if (calls.failed() || start > fde.size || length > fde.size - start) {
                return Failf(Errc::kCorrupt, "invalid LSDA call site at {:#x}", fde.lsda);
            }
            if (landing == 0) {
                continue;
            }
            const auto address = pad_base + landing;
            if (address < pad_base || !module.text.Contains(address) || address % 4 != 0) {
                return Failf(Errc::kCorrupt, "invalid LSDA landing pad at {:#x}", fde.lsda);
            }
            module.landing_pads.push_back(address);
        }
    }
    std::ranges::sort(module.landing_pads);
    const auto duplicates = std::ranges::unique(module.landing_pads);
    module.landing_pads.erase(duplicates.begin(), duplicates.end());
    return {};
}

Range SegmentRange(const nx::Nso& nso, nx::NsoSegmentKind kind) {
    const nx::NsoSegment& segment = nso.segment(kind);
    return {segment.memory_offset, std::uint64_t{segment.memory_offset} + segment.size};
}

}  // namespace

Result<Module> LoadModule(nx::Nso nso) {
    if (!nso.mod0) {
        return Fail(Errc::kCorrupt, "the module has no MOD0 header");
    }
    const nx::Mod0 mod0 = *nso.mod0;
    Module module;
    module.build_id = nso.build_id;
    module.text = SegmentRange(nso, nx::NsoSegmentKind::kText);
    module.rodata = SegmentRange(nso, nx::NsoSegmentKind::kRodata);
    module.data = SegmentRange(nso, nx::NsoSegmentKind::kData);
    module.bss = {mod0.bss_start, mod0.bss_end};
    module.zero_fill = {module.data.end, module.data.end + nso.bss_size};
    module.mod0 = {mod0.offset, std::uint64_t{mod0.offset} + nx::Mod0::kSize};
    if (module.zero_fill.end > nx::kMaxNsoImageSize || module.bss.end > module.zero_fill.end ||
        module.bss.begin > module.bss.end ||
        (module.bss.Size() != 0 && module.bss.begin < module.zero_fill.begin)) {
        return Fail(Errc::kCorrupt, "MOD0 BSS falls outside the NSO zero-fill range");
    }
    module.dynamic = mod0.dynamic;
    module.image = std::move(nso.image);
    const Image image(module.image);
    const auto tags = ReadDynamic(image, module.dynamic);
    if (!tags) {
        return std::unexpected(tags.error());
    }
    BIWA_RETURN_IF_ERROR(ReadInitializers(image, *tags, module));
    auto symbols = ReadSymbols(image, *tags);
    if (!symbols) {
        return std::unexpected(std::move(symbols).error());
    }
    module.symbols = std::move(*symbols);
    BIWA_RETURN_IF_ERROR(ReadRelocations(image, *tags, module.zero_fill.end, module));
    auto fdes = ReadFdes(image, {mod0.eh_frame_hdr_start, mod0.eh_frame_hdr_end}, module.text);
    if (!fdes) {
        return std::unexpected(std::move(fdes).error());
    }
    module.fdes = std::move(*fdes);
    BIWA_RETURN_IF_ERROR(ReadLandingPads(image, module));
    return module;
}

Status ApplyCodePatches(Module& module, std::span<const BiwaCodePatch> patches) {
    std::optional<std::uint64_t> previous;
    for (const auto& patch : patches) {
        if (patch.offset % 4 != 0 || !module.text.Contains(patch.offset) || module.text.end - patch.offset < 4) {
            return Failf(Errc::kInvalidArgument, "code patch at {:#x} is outside aligned .text", patch.offset);
        }
        if (previous && patch.offset <= *previous) {
            return Failf(Errc::kInvalidArgument, "duplicate or unsorted code patch at {:#x}", patch.offset);
        }
        std::uint32_t original;
        std::memcpy(&original, module.image.data() + patch.offset, sizeof(original));
        if (original != patch.expected) {
            return Failf(Errc::kCorrupt, "code patch at {:#x} expected {:#010x}, found {:#010x}",
                         patch.offset, patch.expected, original);
        }
        previous = patch.offset;
    }
    for (const auto& patch : patches) {
        std::memcpy(module.image.data() + patch.offset, &patch.replacement, sizeof(patch.replacement));
    }
    return {};
}

}  // namespace biwa::lift
