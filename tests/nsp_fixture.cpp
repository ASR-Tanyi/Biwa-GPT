// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <optional>
#include <span>

#include "biwa/core/file.h"
#include "biwa/core/hex.h"
#include "biwa/nx/cnmt.h"
#include "support/meta_builder.h"
#include "support/nca_builder.h"
#include "support/patch_builder.h"
#include "support/romfs_builder.h"

namespace {

using namespace biwa::test;
namespace nx = biwa::nx;
constexpr std::uint64_t kTitle = 0;  // Frame fixture port.
constexpr std::uint8_t kUpdateKeySeed = 9;

NcaBuildSection Partition(const std::vector<BuildFile>& files) {
    auto hashed = BuildSha256Section(BuildPfs0(files));
    return {.fs_type = nx::NcaFsType::kPartitionFs, .hash_type = nx::NcaHashType::kHierarchicalSha256,
            .encryption = nx::NcaEncryption::kAesCtr, .hash_data = hashed.hash_data, .data = std::move(hashed.data)};
}

std::vector<std::byte> MakeNsp(const std::vector<NcaBuildSection>& sections,
                               std::optional<std::uint64_t> patch_application = {}) {
    const auto title = patch_application ? *patch_application + 0x800 : kTitle;
    NcaBuildOptions meta;
    meta.content_type = nx::NcaContentType::kMeta;
    meta.program_id = title;
    meta.key_area_key = TestKey(1);
    meta.key_area[2] = TestKey(4);

    auto program = meta;
    program.content_type = nx::NcaContentType::kProgram;
    program.program_id = patch_application.value_or(kTitle);
    program.rights_id[0] = patch_application ? 0xA2 : 0xA1;
    program.ctr_key = TestKey(patch_application ? kUpdateKeySeed : 7);
    auto nca = BuildNca(program, sections);
    CnmtBuildContent content;
    content.id[0] = patch_application ? 0x20 : 0x10;
    content.size = nca.size();
    const auto type = patch_application ? nx::ContentMetaType::kPatch : nx::ContentMetaType::kApplication;
    auto cnmt = BuildCnmt(title, patch_application ? 0x10000 : 0, static_cast<std::uint8_t>(type),
                           patch_application.value_or(0), {content});
    const auto digest = biwa::Sha256Of(nca);
    std::ranges::copy(std::as_bytes(std::span(digest)), cnmt.begin() + 0x30);
    return BuildPfs0({{biwa::ToHex(content.id) + ".nca", std::move(nca)},
                      {"fixture.cnmt.nca", BuildNca(meta, {Partition({{"fixture.cnmt", std::move(cnmt)}})})},
                      {biwa::ToHex(program.rights_id) + ".tik",
                       BuildTicket(program.rights_id, *program.ctr_key, TestKey(2))}});
}

biwa::Status WriteFixtures(const std::filesystem::path& nso, const std::filesystem::path& directory) {
    auto main = biwa::ReadFileBytes(nso);
    if (!main) {
        return std::unexpected(main.error());
    }
    if (main->size() <= 0x40) {
        return biwa::Fail(biwa::Errc::kCorrupt, "the frame NSO is too short for its build ID");
    }
    auto updated_main = *main;
    updated_main[0x40] ^= std::byte{0x80};  // Distinct build ID with the same rendering code.
    const auto npdm = BuildNpdm({}, kTitle);
    const auto exefs = Partition({{"main", std::move(*main)}, {"main.npdm", npdm}});
    const auto updated_exefs = Partition({{"main", updated_main}, {"main.npdm", npdm}});
    const auto image = BuildRomfs({{"fixture.txt", Bytes("Biwa synthetic RomFS\n")}});
    auto hashed = BuildIvfcSection(image);
    NcaBuildSection romfs{
        .fs_type = nx::NcaFsType::kRomFs, .hash_type = nx::NcaHashType::kHierarchicalIntegrity,
        .encryption = nx::NcaEncryption::kAesCtr, .counter_upper = UINT64_C(0x0000000100000000),
        .hash_data = hashed.hash_data, .data = std::move(hashed.data),
    };
    const auto updated_image = BuildRomfs({{"fixture.txt", Bytes("Biwa synthetic patch\n")}});
    const auto updated_hash = BuildIvfcSection(updated_image);
    const auto patch_offset = nx::kNcaHeaderSize + (updated_exefs.data.size() + 0x1FF) / 0x200 * 0x200;
    constexpr auto kPatchCounter = UINT64_C(0x0000000200000000);
    // Small ranges let this tiny RomFS reuse bytes from the base and replace the changed text.
    auto patch = BuildPatchSection(romfs.data, updated_hash.data, TestKey(kUpdateKeySeed), kPatchCounter, patch_offset, 0x10);
    const NcaBuildSection patched_romfs{
        .fs_type = nx::NcaFsType::kRomFs, .hash_type = nx::NcaHashType::kHierarchicalIntegrity,
        .encryption = nx::NcaEncryption::kAesCtrEx, .counter_upper = kPatchCounter,
        .hash_data = updated_hash.hash_data, .patch_info = patch.patch_info, .data = std::move(patch.data),
    };
    const auto keys = TestKeysText(TestKey(1), 0) + "titlekek_00 = " + biwa::ToHex(TestKey(2)) + '\n';
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "synthetic.keys", std::as_bytes(std::span(keys))));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "main.npdm", npdm));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "romfs.expected", image));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "update-romfs.expected", updated_image));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "update-main.expected", updated_main));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "base.nsp", MakeNsp({exefs, romfs})));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "update.nsp", MakeNsp({updated_exefs, patched_romfs}, kTitle)));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "code-only.nsp", MakeNsp({updated_exefs}, kTitle)));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "foreign.nsp", MakeNsp({updated_exefs}, kTitle + 0x1000)));
    romfs.data[hashed.payload_offset] ^= std::byte{1};
    return biwa::WriteFileAtomic(directory / "damaged.nsp", MakeNsp({exefs, romfs}));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        return 2;
    }
    if (const auto result = WriteFixtures(argv[1], argv[2]); !result) {
        std::cerr << result.error() << '\n';
        return 1;
    }
    return 0;
}
