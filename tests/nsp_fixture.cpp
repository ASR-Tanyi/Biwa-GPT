// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <span>

#include "biwa/core/file.h"
#include "biwa/core/hex.h"
#include "biwa/nx/cnmt.h"
#include "support/meta_builder.h"
#include "support/nca_builder.h"
#include "support/romfs_builder.h"

namespace {

using namespace biwa::test;
namespace nx = biwa::nx;
constexpr std::uint64_t kTitle = 0;  // Frame fixture port.

NcaBuildSection Partition(const std::vector<BuildFile>& files) {
    auto hashed = BuildSha256Section(BuildPfs0(files));
    return {.fs_type = nx::NcaFsType::kPartitionFs, .hash_type = nx::NcaHashType::kHierarchicalSha256,
            .encryption = nx::NcaEncryption::kAesCtr, .hash_data = hashed.hash_data, .data = std::move(hashed.data)};
}

std::vector<std::byte> MakeNsp(const NcaBuildSection& exefs, const NcaBuildSection& romfs, nx::ContentMetaType type) {
    NcaBuildOptions meta;
    meta.content_type = nx::NcaContentType::kMeta;
    meta.program_id = kTitle;
    meta.key_area_key = TestKey(1);
    meta.key_area[2] = TestKey(4);

    auto program = meta;
    program.content_type = nx::NcaContentType::kProgram;
    program.rights_id[0] = 0xA1;
    program.ctr_key = TestKey(7);
    auto nca = BuildNca(program, {exefs, romfs});
    CnmtBuildContent content;
    content.id[0] = 0x10;
    content.size = nca.size();
    auto cnmt = BuildCnmt(kTitle, 0, static_cast<std::uint8_t>(type), 0, {content});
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
    const auto exefs = Partition({{"main", std::move(*main)}, {"main.npdm", BuildNpdm({}, kTitle)}});
    const auto image = BuildRomfs({{"fixture.txt", Bytes("Biwa synthetic RomFS\n")}});
    auto hashed = BuildIvfcSection(image);
    NcaBuildSection romfs{
        .fs_type = nx::NcaFsType::kRomFs, .hash_type = nx::NcaHashType::kHierarchicalIntegrity,
        .encryption = nx::NcaEncryption::kAesCtr, .counter_upper = UINT64_C(0x0000000100000000),
        .hash_data = hashed.hash_data, .data = std::move(hashed.data),
    };
    const auto keys = TestKeysText(TestKey(1), 0) + "titlekek_00 = " + biwa::ToHex(TestKey(2)) + '\n';
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "synthetic.keys", std::as_bytes(std::span(keys))));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "romfs.expected", image));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "base.nsp", MakeNsp(exefs, romfs, nx::ContentMetaType::kApplication)));
    BIWA_RETURN_IF_ERROR(biwa::WriteFileAtomic(directory / "update.nsp", MakeNsp(exefs, romfs, nx::ContentMetaType::kPatch)));
    romfs.data[hashed.payload_offset] ^= std::byte{1};
    return biwa::WriteFileAtomic(directory / "damaged.nsp", MakeNsp(exefs, romfs, nx::ContentMetaType::kApplication));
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
