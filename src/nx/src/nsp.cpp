// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/nx/nsp.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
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

struct OpenedPackage {
    std::vector<OpenedNca> ncas;
    Cnmt cnmt;
};

const NcaSection* FindFilesystem(const OpenedNca& nca, NcaFsType type) {
    const auto section = std::ranges::find(nca.header.sections, type, &NcaSection::fs_type);
    return section == nca.header.sections.end() ? nullptr : &*section;
}

Result<StoragePtr> OpenFilesystem(const OpenedNca& nca, const NcaSection& section, const KeySet& keys,
                                  const TicketMap& tickets) {
    auto result = OpenSectionFs(nca.storage, nca.header, section, keys, tickets);
    if (!result) {
        return std::unexpected(std::move(result).error().WithContext(nca.name));
    }
    return result;
}

Result<Cnmt> ReadContentMeta(const OpenedNca& meta, const KeySet& keys, const TicketMap& tickets) {
    const auto* section = FindFilesystem(meta, NcaFsType::kPartitionFs);
    if (!section) {
        return Fail(Errc::kCorrupt, "the meta NCA has no partition file system");
    }
    auto filesystem = OpenFilesystem(meta, *section, keys, tickets);
    if (!filesystem) {
        return std::unexpected(std::move(filesystem).error());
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

Result<OpenedPackage> OpenPackage(StoragePtr storage, const KeySet& keys, TicketMap& tickets) {
    auto package = Pfs0::Open(std::move(storage));
    if (!package) {
        return std::unexpected(std::move(package).error());
    }
    tickets.merge(ReadTickets(*package, [](std::string_view, const Error&) {}));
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
        return Fail(Errc::kUnsupported, "the NSP must contain exactly one meta NCA");
    }
    auto cnmt = ReadContentMeta(*meta, keys, tickets);
    if (!cnmt) {
        return std::unexpected(std::move(cnmt).error());
    }
    return OpenedPackage{std::move(ncas), std::move(*cnmt)};
}

Result<const OpenedNca*> FindPrimaryProgram(const OpenedPackage& package, std::uint64_t application_id) {
    const auto primary_program = [](const auto& record) {
        return record.type == ContentType::kProgram && record.id_offset == 0;
    };
    const auto program = std::ranges::find_if(package.cnmt.contents, primary_program);
    if (program == package.cnmt.contents.end()) {
        return nullptr;
    }
    if (std::ranges::count_if(package.cnmt.contents, primary_program) != 1) {
        return Fail(Errc::kCorrupt, "the NSP identifies more than one primary program NCA");
    }
    const auto name = ToHex(program->id) + ".nca";
    const auto nca = std::ranges::find(package.ncas, name, &OpenedNca::name);
    if (nca == package.ncas.end() || nca->header.content_type != NcaContentType::kProgram ||
        (nca->header.program_id != application_id && nca->header.program_id != package.cnmt.title_id) ||
        nca->storage->Size() != program->size) {
        return Failf(Errc::kCorrupt, "{} must match the program listed in the content metadata", name);
    }
    return &*nca;
}

Result<StoragePtr> OpenEffectiveFilesystem(const OpenedNca& base, const OpenedNca* update, NcaFsType type,
                                           const KeySet& keys, const TicketMap& tickets) {
    const auto* section = update ? FindFilesystem(*update, type) : nullptr;
    if (section) {
        if (!section->HasPatch()) {
            return OpenFilesystem(*update, *section, keys, tickets);
        }
        auto patched = OpenPatchedSectionFs(base.storage, base.header, update->storage, update->header, *section,
                                            keys, tickets);
        if (!patched) {
            return std::unexpected(std::move(patched).error().WithContext(update->name));
        }
        return patched;
    }
    section = FindFilesystem(base, type);
    return section ? OpenFilesystem(base, *section, keys, tickets) : Result<StoragePtr>{StoragePtr{}};
}

}  // namespace

Result<NspProgram> OpenBaseNsp(StoragePtr storage, const KeySet& keys, std::optional<std::uint64_t> expected_title_id,
                               StoragePtr update) {
    TicketMap tickets;
    auto base = OpenPackage(std::move(storage), keys, tickets);
    if (!base) {
        return std::unexpected(std::move(base).error().WithContext("base NSP"));
    }
    if (base->cnmt.type != ContentMetaType::kApplication) {
        return Failf(Errc::kUnsupported, "provide a base application NSP. The supplied package is {}",
                     ContentMetaTypeName(base->cnmt.type));
    }
    const auto title_id = base->cnmt.title_id;
    if (expected_title_id && title_id != *expected_title_id) {
        return Failf(Errc::kInvalidArgument, "NSP title {:016x} does not match the port title {:016x}",
                     title_id, *expected_title_id);
    }
    const auto program = FindPrimaryProgram(*base, title_id);
    if (!program) {
        return std::unexpected(program.error());
    }
    if (!*program) {
        return Fail(Errc::kCorrupt, "the base NSP has no primary program NCA");
    }

    std::optional<OpenedPackage> patch;
    const OpenedNca* patch_program = nullptr;
    if (update) {
        auto package = OpenPackage(std::move(update), keys, tickets);
        if (!package) {
            return std::unexpected(std::move(package).error().WithContext("update NSP"));
        }
        if (package->cnmt.type != ContentMetaType::kPatch) {
            return Failf(Errc::kUnsupported, "provide a patch NSP as the update. The supplied package is {}",
                         ContentMetaTypeName(package->cnmt.type));
        }
        if (package->cnmt.related_title_id != title_id) {
            return Failf(Errc::kInvalidArgument, "update NSP is for application {:016x}. The base title is {:016x}",
                         package->cnmt.related_title_id, title_id);
        }
        if (base->cnmt.related_title_id != 0 && package->cnmt.title_id != base->cnmt.related_title_id) {
            return Failf(Errc::kInvalidArgument, "update NSP ID {:016x} does not match base patch ID {:016x}",
                         package->cnmt.title_id, base->cnmt.related_title_id);
        }
        patch = std::move(*package);
        const auto selected = FindPrimaryProgram(*patch, title_id);
        if (!selected) {
            return std::unexpected(selected.error());
        }
        patch_program = *selected;
    }

    auto exefs_data = OpenEffectiveFilesystem(**program, patch_program, NcaFsType::kPartitionFs, keys, tickets);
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
    auto romfs = OpenEffectiveFilesystem(**program, patch_program, NcaFsType::kRomFs, keys, tickets);
    if (!romfs) {
        return std::unexpected(std::move(romfs).error());
    }
    return NspProgram{title_id, std::move(*exefs), std::move(*romfs)};
}

}  // namespace biwa::nx
