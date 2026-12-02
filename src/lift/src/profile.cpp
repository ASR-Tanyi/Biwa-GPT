// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/lift/profile.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <initializer_list>
#include <optional>
#include <set>
#include <stdexcept>

#include "biwa/core/hex.h"
#include "biwa/core/json.h"

namespace biwa::lift {
namespace {

[[noreturn]] void Invalid(std::string message) {
    throw std::runtime_error("port profile: " + message);
}

void CheckFields(const Json& object, std::initializer_list<std::string_view> allowed, std::string_view name) {
    if (!object.is_object()) {
        Invalid(std::format("{} must be an object", name));
    }
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (std::ranges::find(allowed, it.key()) == allowed.end()) {
            Invalid(std::format("unknown field '{}' in {}", it.key(), name));
        }
    }
}

const Json& Required(const Json& object, std::string_view field) {
    const auto it = object.find(field);
    if (it == object.end()) {
        Invalid(std::format("missing '{}'", field));
    }
    return *it;
}

std::string_view ReadString(const Json& object, std::string_view field) {
    const auto& value = Required(object, field);
    if (!value.is_string() || value.get_ref<const std::string&>().empty()) {
        Invalid(std::format("'{}' must be a nonempty string", field));
    }
    return value.get_ref<const std::string&>();
}

template <std::size_t Size>
std::array<std::uint8_t, Size> ReadHex(const Json& object, std::string_view field) {
    const auto text = ReadString(object, field);
    const auto bytes = text.size() == Size * 2 ? ParseHex(text) : Fail(Errc::kInvalidArgument, "wrong length");
    if (!bytes) {
        Invalid(std::format("'{}' must contain exactly {} hexadecimal digits", field, Size * 2));
    }
    std::array<std::uint8_t, Size> value;
    std::ranges::copy(*bytes, value.begin());
    return value;
}

std::uint64_t ReadAddress(const Json& object, std::string_view field) {
    const auto text = ReadString(object, field);
    if (!text.starts_with("0x")) {
        Invalid(std::format("'{}' must use 0x-prefixed hexadecimal", field));
    }
    std::uint64_t address = 0;
    const auto [end, error] = std::from_chars(text.data() + 2, text.data() + text.size(), address, 16);
    if (error != std::errc{} || end != text.data() + text.size() || address % 4 != 0) {
        Invalid(std::format("'{}' must be an aligned 64-bit hexadecimal address", field));
    }
    return address;
}

const Json& ReadArray(const Json& value, std::string_view field) {
    if (!value.is_array()) {
        Invalid(std::format("'{}' must be an array", field));
    }
    return value;
}

PortRevision& BindingModule(PortModules& modules, const Json& binding) {
    const auto name = ReadString(binding, "module");
    const auto found = modules.find(name);
    if (found == modules.end()) {
        Invalid(std::format("binding names unknown module '{}'", name));
    }
    return found->second;
}

void ReadBindings(const Json& revision, std::string_view field, PortModules& modules,
                  std::map<std::uint64_t, PortBinding> PortRevision::* destination) {
    if (const auto list = revision.find(field); list != revision.end()) {
        for (const auto& binding : ReadArray(*list, field)) {
            CheckFields(binding, {"module", "offset", "callback", "with_context"}, field);
            auto& port = BindingModule(modules, binding);
            const auto offset = ReadAddress(binding, "offset");
            const auto name = ReadString(binding, "callback");
            constexpr std::string_view prefix = "biwa_port_";
            if (!name.starts_with(prefix) || name.size() == prefix.size() ||
                name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") !=
                    std::string_view::npos) {
                Invalid("'callback' must be a C identifier beginning with biwa_port_");
            }
            const auto context = binding.find("with_context");
            if (context != binding.end() && !context->is_boolean()) {
                Invalid("'with_context' must be a boolean");
            }
            const bool with_context = context != binding.end() && context->get<bool>();
            if (!(port.*destination).try_emplace(offset, PortBinding{std::string(name), with_context}).second) {
                Invalid(std::format("duplicate {} binding at {}+{:#x}", field, port.module, offset));
            }
        }
    }
}

PortModules ParseRevision(const Json& revision) {
    const auto& modules = Required(revision, "modules");
    if (!modules.is_object() || !modules.contains("main")) {
        Invalid("modules must be an object with a 'main' module");
    }

    PortModules parsed;
    for (const auto& [name, metadata] : modules.items()) {
        if (!IsPortModuleName(name)) {
            Invalid(std::format("invalid module name '{}'", name));
        }
        CheckFields(metadata, {"build_id", "sha256", "entry"}, "module");
        parsed.try_emplace(name, PortRevision{
            .build_id = ReadHex<32>(metadata, "build_id"),
            .sha256 = ReadHex<32>(metadata, "sha256"),
            .entries = {},
            .hooks = {},
            .takeovers = {},
            .entry = metadata.contains("entry") ? std::optional{ReadAddress(metadata, "entry")} : std::nullopt,
            .module = name,
        });
    }
    ReadBindings(revision, "hooks", parsed, &PortRevision::hooks);
    ReadBindings(revision, "takeovers", parsed, &PortRevision::takeovers);
    if (const auto list = revision.find("entries"); list != revision.end()) {
        std::map<std::string_view, std::set<std::uint64_t>> seen;
        for (const auto& entry : ReadArray(*list, "entries")) {
            CheckFields(entry, {"module", "offset"}, "entries");
            auto& port = BindingModule(parsed, entry);
            const auto offset = ReadAddress(entry, "offset");
            if (!seen[port.module].insert(offset).second) {
                Invalid(std::format("duplicate entry at {}+{:#x}", port.module, offset));
            }
            port.entries.push_back(offset);
        }
    }
    return parsed;
}

}  // namespace

bool IsPortModuleName(std::string_view name) {
    return !name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string_view::npos;
}

PortProfile ReadPortProfile(const std::filesystem::path& path) {
    const auto profile = ReadJson(path);
    if (!profile) {
        Invalid(profile.error().message());
    }
    CheckFields(*profile, {"schema_version", "title_id", "revisions"}, "profile");
    const auto& schema = Required(*profile, "schema_version");
    if (!schema.is_number_integer() || schema != 1) {
        Invalid("schema_version must be 1");
    }
    PortProfile parsed{};
    for (const auto byte : ReadHex<8>(*profile, "title_id")) {
        parsed.title_id = (parsed.title_id << 8) | byte;
    }

    for (const auto& revision : ReadArray(Required(*profile, "revisions"), "revisions")) {
        CheckFields(revision, {"version", "modules", "entries", "hooks", "takeovers"}, "revision");
        const auto name = ReadString(revision, "version");
        if (parsed.revisions.contains(name)) {
            Invalid(std::format("duplicate revision '{}'", name));
        }
        parsed.revisions.emplace(name, ParseRevision(revision));
    }
    return parsed;
}

PortRevision ReadPortRevision(const std::filesystem::path& path, std::string_view version, std::string_view module) {
    auto profile = ReadPortProfile(path);
    const auto revision = profile.revisions.find(version);
    if (revision == profile.revisions.end()) {
        Invalid(std::format("unknown revision '{}'", version));
    }
    const auto selected = revision->second.find(module);
    if (selected == revision->second.end()) {
        Invalid(std::format("unknown module '{}' in revision '{}'", module, version));
    }
    return std::move(selected->second);
}

}  // namespace biwa::lift
