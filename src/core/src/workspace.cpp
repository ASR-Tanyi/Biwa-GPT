// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/core/workspace.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <span>

#include "biwa/core/hex.h"
#include "biwa/core/json.h"

namespace biwa {
namespace {

bool ReadDigest(const Json& object, std::string_view key, Sha256Digest& digest) {
    const auto value = object.find(key);
    if (value == object.end() || !value->is_string()) {
        return false;
    }
    const auto& text = value->get_ref<const std::string&>();
    if (text.size() != 2 * digest.size()) {
        return false;
    }
    const auto bytes = ParseHex(text);
    if (!bytes) {
        return false;
    }
    std::ranges::copy(*bytes, digest.begin());
    return true;
}

}  // namespace

bool IsWorkspaceName(std::string_view name) {
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string_view::npos) {
        return false;
    }
    if (name == "con" || name == "prn" || name == "aux" || name == "nul") {
        return false;
    }
    return !(name.size() == 4 && (name.starts_with("com") || name.starts_with("lpt")) &&
             name.back() >= '0' && name.back() <= '9');
}

Result<Workspace> ReadWorkspace(const std::filesystem::path& directory) {
    auto manifest = ReadJson(directory / "manifest.json");
    if (!manifest) {
        return std::unexpected(std::move(manifest).error());
    }
    const auto& json = *manifest;
    if (!json.is_object() || !json.contains("schema_version") || !json["schema_version"].is_number_integer() ||
        json["schema_version"] != 1 || !json.contains("title_id") || !json["title_id"].is_string() ||
        !json.contains("modules") || !json["modules"].is_object() || !json["modules"].contains("main")) {
        return Fail(Errc::kCorrupt, "workspace manifest requires schema_version 1, a title_id, and modules.main");
    }
    if (json["modules"].size() > kMaxWorkspaceModules) {
        return Fail(Errc::kUnsupported, "workspace has more modules than the game address layout supports");
    }
    Workspace workspace{};
    const auto& title = json["title_id"].get_ref<const std::string&>();
    const auto [end, error] = std::from_chars(title.data(), title.data() + title.size(), workspace.title_id, 16);
    if (title.size() != 16 || error != std::errc{} || end != title.data() + title.size()) {
        return Fail(Errc::kCorrupt, "workspace title_id must contain 16 hexadecimal digits");
    }
    if (const auto revision = json.find("revision"); revision != json.end()) {
        if (!revision->is_string() || revision->get_ref<const std::string&>().empty()) {
            return Fail(Errc::kCorrupt, "workspace revision must be a nonempty string");
        }
        workspace.revision = revision->get<std::string>();
    }
    for (const auto& [name, value] : json["modules"].items()) {
        WorkspaceModule module{.name = name, .build_id = {}, .sha256 = {}};
        if (!IsWorkspaceName(name) || !ReadDigest(value, "build_id", module.build_id) ||
            !ReadDigest(value, "sha256", module.sha256)) {
            return Failf(Errc::kCorrupt, "invalid workspace module '{}' or its digests", name);
        }
        workspace.modules.push_back(std::move(module));
    }
    const auto main = std::ranges::find(workspace.modules, "main", &WorkspaceModule::name);
    std::rotate(workspace.modules.begin(), main, main + 1);
    if (const auto image = json.find("romfs"); image != json.end()) {
        const auto size = image->find("size");
        WorkspaceRomfs romfs{};
        if (size == image->end() || !size->is_number_unsigned() || !ReadDigest(*image, "sha256", romfs.sha256)) {
            return Fail(Errc::kCorrupt, "workspace romfs requires a byte size and SHA-256 digest");
        }
        romfs.size = size->get<std::uint64_t>();
        workspace.romfs = romfs;
    }
    const auto canonical = json.dump();
    workspace.manifest_sha256 = Sha256Of(std::as_bytes(std::span(canonical)));
    return workspace;
}

Status WriteWorkspace(const std::filesystem::path& directory, const Workspace& workspace) {
    auto modules = Json::object();
    for (const auto& module : workspace.modules) {
        modules[module.name] = {{"build_id", ToHex(module.build_id)}, {"sha256", ToHex(module.sha256)}};
    }
    Json manifest = {{"schema_version", 1}, {"title_id", std::format("{:016x}", workspace.title_id)}};
    if (!workspace.revision.empty()) {
        manifest["revision"] = workspace.revision;
    }
    manifest["modules"] = std::move(modules);
    if (const auto& romfs = workspace.romfs) {
        manifest["romfs"] = {{"size", romfs->size}, {"sha256", ToHex(romfs->sha256)}};
    }
    return WriteJson(directory / "manifest.json", manifest);
}

}  // namespace biwa
