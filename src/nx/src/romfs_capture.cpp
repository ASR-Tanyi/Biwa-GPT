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

struct Extent {
    std::uint64_t end;
    std::uint64_t file_offset;
    std::size_t layer = 0;
};

using Extents = std::map<std::uint64_t, Extent>;

Extents::const_iterator FirstExtent(const Extents& extents, std::uint64_t offset) {
    const auto next = extents.upper_bound(offset);
    if (next != extents.begin() && std::prev(next)->second.end > offset) {
        return std::prev(next);
    }
    return next;
}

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
Result<CapturePlan> PlanCapture(const Storage& source, std::span<const std::string_view> prefixes,
                                std::uint64_t limit, const Extents& bases) {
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
    if (!bases.empty()) {
        std::vector<RomfsRange> uncovered;
        for (const auto range : plan.ranges) {
            const auto end = range.offset + range.size;
            auto extent = FirstExtent(bases, range.offset);
            for (auto cursor = range.offset; cursor < end;) {
                if (extent != bases.end() && extent->first <= cursor) {
                    cursor = extent->second.end;
                    ++extent;
                } else {
                    const auto gap_end = extent == bases.end() ? end : std::min(end, extent->first);
                    uncovered.push_back({cursor, gap_end - cursor});
                    cursor = gap_end;
                }
            }
        }
        plan.ranges = std::move(uncovered);
    }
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

class Capture final : public Storage {
   public:
    Capture(StoragePtr source, OutputFile output, std::uint64_t limit, Extents bases)
        : source_(std::move(source)), output_(std::move(output)), limit_(limit), extents_(std::move(bases)) {}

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
    Replay(std::vector<InputFile> files, std::uint64_t size, Extents extents)
        : files_(std::move(files)), size_(size), extents_(std::move(extents)) {}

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
            const auto& record = extent->second;
            BIWA_RETURN_IF_ERROR(files_[record.layer].ReadAt(record.file_offset + offset - extent->first,
                                                           out.first(count)));
            offset += count;
            out = out.subspan(count);
        }
        return {};
    }

    Result<Extents> ValidateBase(const Storage& source) const {
        if (source.Size() != size_) {
            return Fail(Errc::kCorrupt, "Base capture and raw RomFS have different sizes");
        }
        std::array<std::byte, kRecordBytes> captured, raw;
        for (const auto& [offset, extent] : extents_) {
            const auto bytes = static_cast<std::size_t>(extent.end - offset);
            BIWA_RETURN_IF_ERROR(files_[extent.layer].ReadAt(extent.file_offset, std::span(captured).first(bytes)));
            BIWA_RETURN_IF_ERROR(source.Read(offset, std::span(raw).first(bytes)));
            if (!std::equal(captured.begin(), captured.begin() + bytes, raw.begin())) {
                return Failf(Errc::kCorrupt, "Base capture differs from the raw RomFS at offset {:#x}", offset);
            }
        }
        return extents_;
    }

   private:
    const std::vector<InputFile> files_;
    const std::uint64_t size_;
    const Extents extents_;
};

Status MergeRecord(Extents& extents, std::span<const InputFile> files, std::uint64_t offset,
                   std::uint64_t file_offset, std::span<const std::byte> data) {
    std::array<std::byte, kRecordBytes> previous;
    const auto end = offset + data.size();
    auto next = FirstExtent(extents, offset);
    for (auto cursor = offset; cursor < end;) {
        if (next != extents.end() && next->first <= cursor) {
            const auto& extent = next->second;
            const auto count = std::min(end, extent.end) - cursor;
            auto covered = std::span(previous).first(count);
            BIWA_RETURN_IF_ERROR(files[extent.layer].ReadAt(extent.file_offset + cursor - next->first, covered));
            if (!std::ranges::equal(covered, data.subspan(cursor - offset, count))) {
                return Failf(Errc::kCorrupt, "RomFS capture layers disagree at offset {:#x}", cursor);
            }
            cursor += count;
            ++next;
        } else {
            const auto gap_end = next == extents.end() ? end : std::min(end, next->first);
            extents.emplace_hint(next, cursor, Extent{gap_end, file_offset + cursor - offset, files.size() - 1});
            cursor = gap_end;
        }
    }
    return {};
}

Status IndexLayer(Extents& extents, std::span<const InputFile> files, std::uint64_t size) {
    const auto& file = files.back();
    Extents layer;
    std::array<std::byte, kRecordBytes> buffer;
    for (auto pos = std::uint64_t{sizeof(Header)}; pos < file.Size();) {
        Record record;
        BIWA_RETURN_IF_ERROR(file.ReadAt(pos, std::as_writable_bytes(std::span(&record, 1))));
        pos += sizeof(record);
        if (record.size == 0 || record.size > buffer.size() || !RangeFits(pos, record.size, file.Size()) ||
            !RangeFits(record.offset, record.size, size)) {
            return Fail(Errc::kCorrupt, "RomFS capture has an invalid record range");
        }
        const auto end = record.offset + record.size;
        const auto next = FirstExtent(layer, record.offset);
        if (next != layer.end() && next->first < end) {
            return Fail(Errc::kCorrupt, "RomFS capture has overlapping record ranges");
        }
        const auto data = std::span(buffer).first(record.size);
        BIWA_RETURN_IF_ERROR(file.ReadAt(pos, data));
        if (record.digest != Digest(record.offset, data)) {
            return Failf(Errc::kCorrupt, "RomFS record at offset {:#x} failed its SHA-256 check", record.offset);
        }
        layer.emplace_hint(next, record.offset, Extent{end, pos});
        BIWA_RETURN_IF_ERROR(MergeRecord(extents, files, record.offset, pos, data));
        pos += record.size;
    }
    return {};
}

Result<std::shared_ptr<Replay>> OpenReplay(std::span<const std::filesystem::path> paths, const Sha256Digest& manifest,
                                           std::uint64_t limit) {
    if (paths.empty() || limit < sizeof(Header)) {
        return Fail(Errc::kInvalidArgument, "RomFS replay needs capture paths and a valid byte limit");
    }
    Extents extents;
    std::vector<InputFile> files;
    files.reserve(paths.size());
    std::uint64_t size = 0;
    for (const auto& path : paths) {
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
        if (!files.empty() && header.romfs_size != size) {
            return Fail(Errc::kCorrupt, "RomFS capture layers have different logical sizes");
        }
        size = header.romfs_size;
        files.push_back(std::move(*file));
        BIWA_RETURN_IF_ERROR(IndexLayer(extents, files, size));
    }
    return std::make_shared<Replay>(std::move(files), size, std::move(extents));
}

}  // namespace

Result<StoragePtr> CaptureRomfs(StoragePtr source, const std::filesystem::path& path, const Sha256Digest& manifest,
                                std::uint64_t limit, std::span<const std::string_view> include_prefixes,
                                RomfsCaptureSummary* summary, std::span<const std::filesystem::path> base_captures) {
    if (!source || limit < sizeof(Header)) {
        return Fail(Errc::kInvalidArgument, "RomFS capture needs a source and a valid byte limit");
    }
    Extents bases;
    if (!base_captures.empty()) {
        auto base = OpenReplay(base_captures, manifest, limit);
        if (!base) {
            return std::unexpected(std::move(base).error());
        }
        auto covered = (*base)->ValidateBase(*source);
        if (!covered) {
            return std::unexpected(std::move(covered).error());
        }
        bases = std::move(*covered);
    }
    CapturePlan plan;
    if (!include_prefixes.empty()) {
        auto planned = PlanCapture(*source, include_prefixes, limit, bases);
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
    auto capture = std::make_shared<Capture>(std::move(source), std::move(*file), limit, std::move(bases));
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
    return ReplayRomfs(std::span(&path, 1), manifest, limit);
}

Result<StoragePtr> ReplayRomfs(std::span<const std::filesystem::path> paths, const Sha256Digest& manifest,
                               std::uint64_t limit) {
    auto replay = OpenReplay(paths, manifest, limit);
    if (!replay) {
        return std::unexpected(std::move(replay).error());
    }
    return std::move(*replay);
}

}  // namespace biwa::nx
