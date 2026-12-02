// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/nx/nsp.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/hex.h"
#include "biwa/nx/cnmt.h"
#include "biwa/nx/content.h"

namespace biwa::nx {
namespace {

struct OpenedNca {
    std::string name;
    StoragePtr storage;
    NcaHeader header;
};

Result<StoragePtr> OpenFilesystem(const OpenedNca& nca, NcaFsType type, const KeySet& keys,
                                  const TicketMap& tickets) {
    const auto section = std::ranges::find(nca.header.sections, type, &NcaSection::fs_type);
    if (section == nca.header.sections.end()) {
        return StoragePtr{};
    }
    auto result = OpenSectionFs(nca.storage, nca.header, *section, keys, tickets);
    if (!result) {
        return std::unexpected(std::move(result).error().WithContext(nca.name));
    }
    return result;
}

Result<Cnmt> ReadContentMeta(const OpenedNca& meta, const KeySet& keys, const TicketMap& tickets) {
    auto filesystem = OpenFilesystem(meta, NcaFsType::kPartitionFs, keys, tickets);
    if (!filesystem) {
        return std::unexpected(std::move(filesystem).error());
    }
    if (!*filesystem) {
        return Fail(Errc::kCorrupt, "the meta NCA has no partition file system");
    }
    auto pfs = Pfs0::Open(std::move(*filesystem));
    if (!pfs) {
        return std::unexpected(std::move(pfs).error().WithContext(meta.name));
    }
    const auto is_cnmt = [](const auto& entry) { return entry.name.ends_with(".cnmt"); };
    const auto entry = std::ranges::find_if(pfs->entries(), is_cnmt);
    if (entry == pfs->entries().end() || std::ranges::count_if(pfs->entries(), is_cnmt) != 1) {
        return Fail(Errc::kCorrupt, "the meta NCA must contain exactly one .cnmt file");
    }
    constexpr std::uint64_t kMaxContentMetaSize = 16 * 1024 * 1024;
    if (entry->size > kMaxContentMetaSize) {
        return Fail(Errc::kCorrupt, "content metadata is too large");
    }
    const auto storage = pfs->OpenEntry(*entry);
    if (!storage) {
        return std::unexpected(storage.error());
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(entry->size));
    BIWA_RETURN_IF_ERROR((*storage)->Read(0, bytes));
    return ParseCnmt(bytes);
}

}  // namespace

Result<NspProgram> OpenBaseNsp(StoragePtr storage, const KeySet& keys, std::uint64_t title_id) {
    const auto package = Pfs0::Open(std::move(storage));
    if (!package) {
        return std::unexpected(Error(package.error()).WithContext("NSP"));
    }
    const auto tickets = ReadTickets(*package, [](std::string_view, const Error&) {});
    std::vector<OpenedNca> ncas;
    for (const auto& entry : package->entries()) {
        if (!entry.name.ends_with(".nca")) {
            continue;
        }
        auto nca = package->OpenEntry(entry);
        if (!nca) {
            return std::unexpected(std::move(nca).error());
        }
        auto header = ReadNcaHeader(**nca, keys);
        if (!header) {
            return std::unexpected(std::move(header).error().WithContext(entry.name));
        }
        ncas.push_back({entry.name, std::move(*nca), std::move(*header)});
    }
    const auto is_meta = [](const auto& nca) { return nca.header.content_type == NcaContentType::kMeta; };
    const auto meta = std::ranges::find_if(ncas, is_meta);
    if (meta == ncas.end() || std::ranges::count_if(ncas, is_meta) != 1) {
        return Fail(Errc::kUnsupported, "provide a base NSP with one meta NCA");
    }
    const auto cnmt = ReadContentMeta(*meta, keys, tickets);
    if (!cnmt) {
        return std::unexpected(cnmt.error());
    }
    if (cnmt->type != ContentMetaType::kApplication) {
        return Failf(Errc::kUnsupported, "provide a base application NSP. The supplied package is {}",
                     ContentMetaTypeName(cnmt->type));
    }
    if (cnmt->title_id != title_id) {
        return Failf(Errc::kInvalidArgument, "NSP title {:016x} does not match the port title {:016x}",
                     cnmt->title_id, title_id);
    }
    const auto primary_program = [](const auto& record) {
        return record.type == ContentType::kProgram && record.id_offset == 0;
    };
    const auto program = std::ranges::find_if(cnmt->contents, primary_program);
    if (program == cnmt->contents.end() || std::ranges::count_if(cnmt->contents, primary_program) != 1) {
        return Fail(Errc::kCorrupt, "the NSP must identify one primary program NCA");
    }
    const auto name = ToHex(program->id) + ".nca";
    const auto nca = std::ranges::find(ncas, name, &OpenedNca::name);
    if (nca == ncas.end() || nca->header.content_type != NcaContentType::kProgram ||
        nca->header.program_id != title_id || nca->storage->Size() != program->size) {
        return Failf(Errc::kCorrupt, "{} must match the program listed in the content metadata", name);
    }
    auto exefs_data = OpenFilesystem(*nca, NcaFsType::kPartitionFs, keys, tickets);
    if (!exefs_data) {
        return std::unexpected(std::move(exefs_data).error());
    }
    if (!*exefs_data) {
        return Fail(Errc::kCorrupt, "the program NCA has no ExeFS section");
    }
    auto exefs = Pfs0::Open(std::move(*exefs_data));
    if (!exefs) {
        return std::unexpected(std::move(exefs).error().WithContext("ExeFS"));
    }
    auto romfs = OpenFilesystem(*nca, NcaFsType::kRomFs, keys, tickets);
    if (!romfs) {
        return std::unexpected(std::move(romfs).error());
    }
    return NspProgram{std::move(*exefs), std::move(*romfs)};
}

}  // namespace biwa::nx
