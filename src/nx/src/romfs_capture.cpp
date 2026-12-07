// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/nx/romfs_capture.h"

#include <algorithm>
#include <format>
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

struct RomfsRange {
    std::uint64_t offset;
    std::uint64_t size;
};

struct RomfsHeader {
    std::uint64_t size;
    std::array<RomfsRange, 4> tables;
    std::uint64_t data_offset;
};
static_assert(sizeof(RomfsHeader) == 0x50);

struct DirectoryEntry {
    std::uint32_t parent, sibling, first_dir, first_file, next_hash, name_size;
};

struct FileEntry {
    std::uint32_t parent, sibling;
    RomfsRange data;
    std::uint32_t next_hash, name_size;
};
static_assert(sizeof(DirectoryEntry) == 0x18 && sizeof(FileEntry) == 0x20);

constexpr std::uint32_t kNoEntry = 0xffffffff;
constexpr std::size_t kMaxRomfsPath = 4096;

bool IsPathComponent(std::string_view name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of(std::string_view("/\\\0", 3)) == std::string_view::npos;
}

bool IsPathPrefix(std::string_view prefix) {
    if (prefix.empty() || prefix.size() > kMaxRomfsPath) {
        return false;
    }
    if (prefix.starts_with('/')) {
        prefix.remove_prefix(1);
    } else if (prefix.size() >= 2 && prefix[1] == ':') {
        return false;
    }
    while (!prefix.empty()) {
        const auto slash = prefix.find('/');
        if (!IsPathComponent(prefix.substr(0, slash))) {
            return false;
        }
        prefix.remove_prefix(slash == std::string_view::npos ? prefix.size() : slash + 1);
    }
    return true;
}

template <class Entry>
Result<std::pair<Entry, std::string_view>> ReadRomfsEntry(std::span<const std::byte> table, std::size_t offset) {
    if (offset % 4 || !RangeFits(offset, sizeof(Entry), table.size())) {
        return Failf(Errc::kCorrupt, "RomFS metadata entry {:#x} is outside its table", offset);
    }
    Entry entry;
    std::memcpy(&entry, table.data() + offset, sizeof(entry));
    if (entry.name_size > 0x300 || !RangeFits(offset + sizeof(Entry), entry.name_size, table.size())) {
        return Failf(Errc::kCorrupt, "RomFS metadata entry {:#x} has an invalid name size", offset);
    }
    return std::pair{entry, std::string_view(reinterpret_cast<const char*>(table.data() + offset + sizeof(Entry)),
                                             entry.name_size)};
}

struct CapturePlan {
    RomfsCaptureSummary summary{.packed_bytes = sizeof(Header)};
    std::vector<RomfsRange> ranges;
};

// Walk the directory/file sibling chains, as in the original Biwa RomFS reader. Keep the
// hash tables too, so the guest filesystem can find the captured files by their original paths.
Result<CapturePlan> PlanCapture(const Storage& source, std::span<const std::string_view> prefixes, std::uint64_t limit) {
    for (const auto prefix : prefixes) {
        if (!IsPathPrefix(prefix)) {
            return Failf(Errc::kInvalidArgument, "invalid RomFS path prefix '{}'. Use a RomFS path such as "
                         "region_common/shader/.", prefix);
        }
    }
    const auto header = ReadStruct<RomfsHeader>(source, 0);
    if (!header) {
        return std::unexpected(header.error());
    }
    if (header->size != sizeof(RomfsHeader) || header->data_offset < header->size || header->data_offset > source.Size()) {
        return Fail(Errc::kCorrupt, "invalid RomFS header or data offset");
    }
    CapturePlan plan;
    plan.ranges.push_back({0, sizeof(RomfsHeader)});
    auto metadata_bytes = header->size;
    for (const auto range : header->tables) {
        if (!RangeFits(range.offset, range.size, source.Size())) {
            return Fail(Errc::kCorrupt, "RomFS metadata table is outside the image");
        }
        if (!RangeFits(metadata_bytes, range.size, limit)) {
            return Failf(Errc::kUnsupported, "RomFS metadata exceeds the {}-byte capture limit", limit);
        }
        metadata_bytes += range.size;
        if (range.size) {
            plan.ranges.push_back(range);
        }
    }
    const auto& dir_table = header->tables[1];
    const auto& file_table = header->tables[3];
    std::vector<std::byte> dirs(dir_table.size), files(file_table.size);
    BIWA_RETURN_IF_ERROR(source.Read(dir_table.offset, dirs));
    BIWA_RETURN_IF_ERROR(source.Read(file_table.offset, files));
    struct Pending {
        std::uint32_t offset, parent;
        std::size_t parent_length;
    };
    std::vector<Pending> pending{{0, 0, 0}};
    std::string path;
    std::vector<bool> matched(prefixes.size());
    auto budget = dirs.size() / sizeof(DirectoryEntry) + files.size() / sizeof(FileEntry);
    while (!pending.empty()) {
        const auto [offset, parent, parent_length] = pending.back();
        pending.pop_back();
        const auto dir = ReadRomfsEntry<DirectoryEntry>(dirs, offset);
        if (!dir) {
            return std::unexpected(dir.error());
        }
        const auto& [directory, name] = *dir;
        if (budget == 0 || directory.parent != parent ||
            (offset == 0 ? !name.empty() || directory.sibling != kNoEntry : !IsPathComponent(name))) {
            return Fail(Errc::kCorrupt, "invalid RomFS directory tree");
        }
        --budget;
        path.resize(parent_length);
        if (offset != 0) {
            path.append("/").append(name);
        }
        if (path.size() > kMaxRomfsPath) {
            return Fail(Errc::kCorrupt, "RomFS directory path is too long");
        }
        const auto directory_length = path.size();
        for (auto at = directory.first_file; at != kNoEntry;) {
            const auto file = ReadRomfsEntry<FileEntry>(files, at);
            if (!file) {
                return std::unexpected(file.error());
            }
            const auto& [entry, filename] = *file;
            if (budget == 0 || entry.parent != offset || !IsPathComponent(filename) ||
                !RangeFits(entry.data.offset, entry.data.size, source.Size() - header->data_offset)) {
                return Fail(Errc::kCorrupt, "invalid RomFS file entry or data range");
            }
            --budget;
            path.append("/").append(filename);
            bool include = false;
            for (std::size_t i = 0; i < prefixes.size(); ++i) {
                const auto prefix = prefixes[i];
                auto candidate = std::string_view(path);
                if (!prefix.starts_with('/')) {
                    candidate.remove_prefix(1);
                }
                if (candidate.starts_with(prefix) &&
                    (prefix.ends_with('/') || candidate.size() == prefix.size() || candidate[prefix.size()] == '/')) {
                    matched[i] = include = true;
                }
            }
            if (include) {
                ++plan.summary.files;
                if (!RangeFits(plan.summary.file_bytes, entry.data.size, UINT64_MAX)) {
                    return Fail(Errc::kCorrupt, "RomFS selected file sizes overflow");
                }
                plan.summary.file_bytes += entry.data.size;
                if (entry.data.size) {
                    plan.ranges.push_back({header->data_offset + entry.data.offset, entry.data.size});
                }
            }
            path.resize(directory_length);
            at = entry.sibling;
        }
        if (directory.sibling != kNoEntry) {
            pending.push_back({directory.sibling, parent, parent_length});
        }
        if (directory.first_dir != kNoEntry) {
            pending.push_back({directory.first_dir, offset, directory_length});
        }
    }
    for (std::size_t i = 0; i < prefixes.size(); ++i) {
        if (!matched[i]) {
            return Failf(Errc::kNotFound, "RomFS prefix '{}' matched no files", prefixes[i]);
        }
    }
    std::ranges::sort(plan.ranges, {}, &RomfsRange::offset);
    std::size_t merged = 0;
    for (const auto range : plan.ranges) {
        if (merged && range.offset <= plan.ranges[merged - 1].offset + plan.ranges[merged - 1].size) {
            auto& last = plan.ranges[merged - 1];
            last.size = std::max(last.size, range.offset + range.size - last.offset);
        } else {
            plan.ranges[merged++] = range;
        }
    }
    plan.ranges.resize(merged);
    for (const auto range : plan.ranges) {
        const auto overhead = sizeof(Record) * ((range.size - 1) / kRecordBytes + 1);
        auto& packed = plan.summary.packed_bytes;
        if (!RangeFits(packed, range.size, limit) || !RangeFits(packed + range.size, overhead, limit)) {
            return Failf(Errc::kUnsupported, "RomFS selection of {} files ({} bytes) exceeds the {}-byte capture limit "
                         "with metadata and record overhead. Choose narrower prefixes.",
                         plan.summary.files, plan.summary.file_bytes, limit);
        }
        packed += range.size + overhead;
    }
    return plan;
}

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
                                std::uint64_t limit, std::span<const std::string_view> include_prefixes,
                                RomfsCaptureSummary* summary) {
    if (!source || limit < sizeof(Header)) {
        return Fail(Errc::kInvalidArgument, "RomFS capture needs a source and a valid byte limit");
    }
    CapturePlan plan;
    if (!include_prefixes.empty()) {
        auto planned = PlanCapture(*source, include_prefixes, limit);
        if (!planned) {
            return std::unexpected(std::move(planned).error());
        }
        plan = std::move(*planned);
    }
    auto file = OutputFile::Create(path, true);
    if (!file) {
        return std::unexpected(std::move(file).error());
    }
    const Header header{kMagic, source->Size(), manifest};
    BIWA_RETURN_IF_ERROR(file->WriteAt(0, std::as_bytes(std::span(&header, 1))));
    auto capture = std::make_shared<Capture>(std::move(source), std::move(*file), limit);
    std::array<std::byte, kRecordBytes> buffer;
    for (const auto range : plan.ranges) {
        for (std::uint64_t copied = 0; copied < range.size;) {
            const auto count = std::min<std::uint64_t>(range.size - copied, buffer.size());
            auto result = capture->Read(range.offset + copied, std::span(buffer).first(count));
            if (!result) {
                capture.reset();
                std::error_code error;
                std::filesystem::remove(path, error);
                return std::unexpected(std::move(result).error().WithContext("pre-packing RomFS"));
            }
            copied += count;
        }
    }
    if (summary) {
        *summary = plan.summary;
    }
    return capture;
}

Result<StoragePtr> ReplayRomfs(const std::filesystem::path& path, const Sha256Digest& manifest, std::uint64_t limit) {
    if (limit < sizeof(Header)) {
        return Fail(Errc::kInvalidArgument, "RomFS replay needs a valid byte limit");
    }
    auto file = InputFile::Open(path);
    if (!file) {
        return std::unexpected(std::move(file).error());
    }
    if (file->Size() < sizeof(Header)) {
        return Fail(Errc::kCorrupt, "RomFS capture has an invalid size");
    }
    if (file->Size() > limit) {
        return Failf(Errc::kUnsupported, "RomFS capture has {} bytes, exceeding the {}-byte replay limit",
                     file->Size(), limit);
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
