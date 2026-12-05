// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/nx/romfs_capture.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <mutex>

namespace biwa::nx {
namespace {

constexpr std::array kMagic{'B', 'I', 'W', 'A', 'R', 'F', 'S', '1'};
constexpr std::size_t kRecordBytes = 64 * 1024;

struct Header {
    std::array<char, 8> magic;
    std::uint64_t romfs_size;
    Sha256Digest manifest;
};

struct Record {
    std::uint64_t offset;
    std::uint64_t size;
    Sha256Digest digest;
};

static_assert(sizeof(Header) == 48 && sizeof(Record) == 48);

Sha256Digest Digest(std::uint64_t offset, std::span<const std::byte> bytes) {
    const std::array range{offset, std::uint64_t{bytes.size()}};
    Sha256 hash;
    hash.Update(std::as_bytes(std::span(range)));
    hash.Update(bytes);
    return hash.Finish();
}

struct Extent {
    std::uint64_t end;
    std::uint64_t file_offset;
};

using Extents = std::map<std::uint64_t, Extent>;

Extents::const_iterator FirstExtent(const Extents& extents, std::uint64_t offset) {
    const auto next = extents.upper_bound(offset);
    if (next != extents.begin() && std::prev(next)->second.end > offset) {
        return std::prev(next);
    }
    return next;
}

class Capture final : public Storage {
   public:
    Capture(StoragePtr source, OutputFile output, std::uint64_t limit)
        : source_(std::move(source)), output_(std::move(output)), limit_(limit) {}

    std::uint64_t Size() const override { return source_->Size(); }

    Status Read(std::uint64_t offset, std::span<std::byte> out) const override {
        BIWA_RETURN_IF_ERROR(source_->Read(offset, out));
        const std::lock_guard lock(mutex_);
        const auto end = offset + out.size();
        auto next = FirstExtent(extents_, offset);
        for (auto cursor = offset; cursor < end;) {
            if (next != extents_.end() && next->first <= cursor) {
                cursor = next->second.end;
                ++next;
                continue;
            }
            const auto gap_end = next == extents_.end() ? end : std::min(end, next->first);
            const auto count = std::min<std::uint64_t>(gap_end - cursor, kRecordBytes);
            BIWA_RETURN_IF_ERROR(Append(cursor, out.subspan(cursor - offset, count), next));
            cursor += count;
        }
        return {};
    }

   private:
    Status Append(std::uint64_t offset, std::span<const std::byte> bytes, Extents::const_iterator next) const {
        if (!RangeFits(written_, sizeof(Record) + bytes.size(), limit_)) {
            return Failf(Errc::kUnsupported, "RomFS capture reached its {}-byte limit at offset {:#x}", limit_, offset);
        }
        const Record record{offset, bytes.size(), Digest(offset, bytes)};
        const auto data_offset = written_ + sizeof(record);
        auto status = output_.WriteAt(written_, std::as_bytes(std::span(&record, 1)));
        if (status) {
            status = output_.WriteAt(data_offset, bytes);
        }
        if (!status) {
            (void)output_.SetSize(written_);
            return status;
        }
        extents_.emplace_hint(next, offset, Extent{offset + bytes.size(), data_offset});
        written_ = data_offset + bytes.size();
        return {};
    }

    StoragePtr source_;
    mutable OutputFile output_;
    const std::uint64_t limit_;
    mutable std::mutex mutex_;
    mutable Extents extents_;
    mutable std::uint64_t written_ = sizeof(Header);
};

class Replay final : public Storage {
   public:
    Replay(InputFile file, std::uint64_t size, Extents extents)
        : file_(std::move(file)), size_(size), extents_(std::move(extents)) {}

    std::uint64_t Size() const override { return size_; }

    Status CheckRead(std::uint64_t offset, std::uint64_t size) const override {
        BIWA_RETURN_IF_ERROR(Storage::CheckRead(offset, size));
        const auto end = offset + size;
        auto extent = FirstExtent(extents_, offset);
        while (offset < end) {
            if (extent == extents_.end() || extent->first > offset) {
                const auto gap_end = extent == extents_.end() ? end : std::min(end, extent->first);
                return Failf(Errc::kNotFound, "RomFS range [{:#x}, {:#x}) is absent from the capture", offset, gap_end);
            }
            offset = extent->second.end;
            ++extent;
        }
        return {};
    }

    Status Read(std::uint64_t offset, std::span<std::byte> out) const override {
        BIWA_RETURN_IF_ERROR(CheckRead(offset, out.size()));
        for (auto extent = FirstExtent(extents_, offset); !out.empty(); ++extent) {
            const auto count = std::min<std::uint64_t>(extent->second.end - offset, out.size());
            BIWA_RETURN_IF_ERROR(file_.ReadAt(extent->second.file_offset + offset - extent->first, out.first(count)));
            offset += count;
            out = out.subspan(count);
        }
        return {};
    }

   private:
    InputFile file_;
    const std::uint64_t size_;
    const Extents extents_;
};

}  // namespace

Result<StoragePtr> CaptureRomfs(StoragePtr source, const std::filesystem::path& path, const Sha256Digest& manifest,
                                std::uint64_t limit) {
    if (!source || limit < sizeof(Header) || limit > kRomfsCaptureLimit) {
        return Fail(Errc::kInvalidArgument, "RomFS capture needs a source and a valid byte limit");
    }
    auto file = OutputFile::Create(path, true);
    if (!file) {
        return std::unexpected(std::move(file).error());
    }
    const Header header{kMagic, source->Size(), manifest};
    BIWA_RETURN_IF_ERROR(file->WriteAt(0, std::as_bytes(std::span(&header, 1))));
    return std::make_shared<Capture>(std::move(source), std::move(*file), limit);
}

Result<StoragePtr> ReplayRomfs(const std::filesystem::path& path, const Sha256Digest& manifest) {
    auto file = InputFile::Open(path);
    if (!file) {
        return std::unexpected(std::move(file).error());
    }
    if (file->Size() < sizeof(Header) || file->Size() > kRomfsCaptureLimit) {
        return Fail(Errc::kCorrupt, "RomFS capture has an invalid size");
    }
    Header header;
    BIWA_RETURN_IF_ERROR(file->ReadAt(0, std::as_writable_bytes(std::span(&header, 1))));
    if (header.magic != kMagic || header.manifest != manifest) {
        return Fail(Errc::kCorrupt, "RomFS capture format or game manifest does not match");
    }
    Extents extents;
    std::array<std::byte, kRecordBytes> buffer;
    for (auto pos = std::uint64_t{sizeof(Header)}; pos < file->Size();) {
        Record record;
        BIWA_RETURN_IF_ERROR(file->ReadAt(pos, std::as_writable_bytes(std::span(&record, 1))));
        pos += sizeof(record);
        if (record.size == 0 || record.size > buffer.size() || !RangeFits(pos, record.size, file->Size()) ||
            !RangeFits(record.offset, record.size, header.romfs_size)) {
            return Fail(Errc::kCorrupt, "RomFS capture has an invalid record range");
        }
        const auto end = record.offset + record.size;
        const auto next = FirstExtent(extents, record.offset);
        if (next != extents.end() && next->first < end) {
            return Fail(Errc::kCorrupt, "RomFS capture has overlapping record ranges");
        }
        const auto data = std::span(buffer).first(record.size);
        BIWA_RETURN_IF_ERROR(file->ReadAt(pos, data));
        if (record.digest != Digest(record.offset, data)) {
            return Failf(Errc::kCorrupt, "RomFS record at offset {:#x} failed its SHA-256 check", record.offset);
        }
        extents.emplace_hint(next, record.offset, Extent{end, pos});
        pos += record.size;
    }
    return std::make_shared<Replay>(std::move(*file), header.romfs_size, std::move(extents));
}

}  // namespace biwa::nx
