// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/core/coverage.h"

#include <charconv>
#include <format>
#include <set>
#include <string_view>
#include <utility>

#include "biwa/core/hex.h"
#include "biwa/core/json.h"

namespace biwa {

Result<std::vector<std::uint64_t>> ReadCoverage(const std::filesystem::path& path, std::span<const std::uint8_t, 32> build_id,
                                                std::span<const std::uint8_t, 32> sha256) {
    const auto json = ReadJson(path);
    if (!json) {
        return std::unexpected(json.error());
    }
    if (!json->is_object() || json->size() != 4 || !json->contains("schema_version") ||
        !json->at("schema_version").is_number_integer() || json->at("schema_version") != 1 ||
        !json->contains("entries") || !json->at("entries").is_array()) {
        return Fail(Errc::kCorrupt, "invalid coverage snapshot");
    }
    if (!json->contains("build_id") || !json->contains("sha256") ||
        json->at("build_id") != ToHex(build_id) || json->at("sha256") != ToHex(sha256)) {
        return Fail(Errc::kInvalidArgument, "coverage snapshot is for a different NSO revision");
    }
    std::set<std::uint64_t> offsets;
    for (const auto& entry : json->at("entries")) {
        if (!entry.is_string()) {
            return Fail(Errc::kCorrupt, "coverage entries must be hexadecimal offsets");
        }
        const std::string_view text = entry.get_ref<const std::string&>();
        if (!text.starts_with("0x")) {
            return Fail(Errc::kCorrupt, "coverage offsets require a 0x prefix");
        }
        std::uint64_t offset = 0;
        const auto [end, error] = std::from_chars(text.data() + 2, text.data() + text.size(), offset, 16);
        if (error != std::errc{} || end != text.data() + text.size() || offset % 4 != 0) {
            return Fail(Errc::kCorrupt, "invalid or unaligned coverage offset");
        }
        offsets.insert(offset);
    }
    return std::vector<std::uint64_t>(offsets.begin(), offsets.end());
}

Status WriteCoverage(const std::filesystem::path& path, std::span<const std::uint8_t, 32> build_id, std::span<const std::uint8_t, 32> sha256,
                     std::span<const std::uint64_t> offsets) {
    Json entries = Json::array();
    for (const auto offset : offsets) {
        entries.push_back(std::format("{:#x}", offset));
    }
    return WriteJson(path, Json{{"schema_version", 1}, {"build_id", ToHex(build_id)},
                               {"sha256", ToHex(sha256)}, {"entries", std::move(entries)}});
}

}  // namespace biwa
