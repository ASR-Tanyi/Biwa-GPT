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
#include "biwa/runtime/boot.h"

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

std::uint64_t ParseAddress(const Json& value, std::string_view field) {
    if (!value.is_string()) {
        Invalid(std::format("'{}' must use 0x-prefixed hexadecimal", field));
    }
    const auto& text = value.get_ref<const std::string&>();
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

std::uint64_t ReadAddress(const Json& object, std::string_view field) {
    return ParseAddress(Required(object, field), field);
}

std::uint32_t ReadWord(const Json& value) {
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        if (text.size() == 10 && text.starts_with("0x")) {
            std::uint32_t word;
            const auto [end, error] = std::from_chars(text.data() + 2, text.data() + text.size(), word, 16);
            if (error == std::errc{} && end == text.data() + text.size()) {
                return word;
            }
        }
    }
    Invalid("patch words must use 0x followed by exactly eight hexadecimal digits");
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
            CheckFields(binding, {"module", "offset", "symbol", "callback", "with_context"}, field);
            auto& port = BindingModule(modules, binding);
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
            if (binding.contains("symbol")) {
                if (field != "takeovers" || binding.contains("offset")) {
                    Invalid("'symbol' is only valid for a takeover without an offset");
                }
                const auto symbol = ReadString(binding, "symbol");
                if (symbol.contains('\0') ||
                    !port.symbol_takeovers.try_emplace(std::string(symbol), PortBinding{std::string(name), with_context}).second) {
                    Invalid(std::format("invalid or duplicate takeover for symbol '{}' in {}", symbol, port.module));
                }
                continue;
            }
            const auto offset = ReadAddress(binding, "offset");
            if (!(port.*destination).try_emplace(offset, PortBinding{std::string(name), with_context}).second) {
                Invalid(std::format("duplicate {} binding at {}+{:#x}", field, port.module, offset));
            }
        }
    }
}

void ReadPatches(const Json& revision, PortModules& modules) {
    if (const auto list = revision.find("patches"); list != revision.end()) {
        for (const auto& patch : ReadArray(*list, "patches")) {
            CheckFields(patch, {"module", "offset", "expected", "replacement"}, "patches");
            auto& port = BindingModule(modules, patch);
            const auto offset = ReadAddress(patch, "offset");
            const auto& expected = ReadArray(Required(patch, "expected"), "expected");
            const auto& replacement = ReadArray(Required(patch, "replacement"), "replacement");
            if (expected.empty() || expected.size() != replacement.size() ||
                expected.size() - 1 > (UINT64_MAX - offset) / 4) {
                Invalid("patches require equal nonempty expected and replacement word arrays in range");
            }
            for (std::size_t i = 0; i < expected.size(); ++i) {
                port.patches.push_back({offset + 4 * i, ReadWord(expected[i]), ReadWord(replacement[i])});
            }
        }
    }
    for (auto& [name, port] : modules) {
        std::ranges::sort(port.patches, {}, &BiwaCodePatch::offset);
        if (std::ranges::adjacent_find(port.patches, {}, &BiwaCodePatch::offset) != port.patches.end()) {
            Invalid(std::format("overlapping patches in {}", name));
        }
    }
}

void ReadAnalysisHints(const Json& revision, PortModules& modules) {
    if (const auto list = revision.find("data_ranges"); list != revision.end()) {
        for (const auto& range : ReadArray(*list, "data_ranges")) {
            CheckFields(range, {"module", "begin", "end"}, "data_ranges");
            auto& ranges = BindingModule(modules, range).analysis.data_ranges;
            const Range data{ReadAddress(range, "begin"), ReadAddress(range, "end")};
            if (data.begin >= data.end) {
                Invalid("data_ranges must have begin < end");
            }
            ranges.push_back(data);
        }
    }
    if (const auto list = revision.find("jump_tables"); list != revision.end()) {
        for (const auto& table : ReadArray(*list, "jump_tables")) {
            CheckFields(table, {"module", "branch", "targets"}, "jump_tables");
            auto& tables = BindingModule(modules, table).analysis.jump_tables;
            const auto [hint, inserted] = tables.try_emplace(ReadAddress(table, "branch"));
            const auto& targets = ReadArray(Required(table, "targets"), "targets");
            if (!inserted || targets.empty() || targets.size() > 0x10000) {
                Invalid("jump_tables require unique branches and between 1 and 65536 targets");
            }
            for (const auto& target : targets) {
                hint->second.push_back(ParseAddress(target, "target"));
            }
            std::ranges::sort(hint->second);
            if (std::ranges::adjacent_find(hint->second) != hint->second.end()) {
                Invalid("duplicate jump table target");
            }
        }
    }
    for (auto& [name, port] : modules) {
        auto& ranges = port.analysis.data_ranges;
        std::ranges::sort(ranges, {}, &Range::begin);
        if (std::ranges::adjacent_find(ranges, [](const Range& a, const Range& b) { return a.end > b.begin; }) !=
            ranges.end()) {
            Invalid(std::format("overlapping data_ranges in {}", name));
        }
    }
}

PortRuntime ReadRuntime(const Json& settings) {
    CheckFields(settings, {"stack_size", "max_blocks", "run_main_initializers", "apply_main_relocations",
                           "main_thread_handle", "boot_rtld", "heap_capacity", "system_resource_size"}, "runtime");
    PortRuntime options;
    if (const auto size = settings.find("stack_size"); size != settings.end()) {
        const auto bytes = size->is_number_unsigned() ? size->get<std::uint64_t>() : 0;
        if (bytes == 0 || bytes % runtime::kBootStackPageSize || bytes > runtime::kMaxBootStackSize) {
            Invalid("runtime stack_size must be page aligned and between 4 KiB and 64 MiB");
        }
        options.stack_size = bytes;
    }
    if (const auto size = settings.find("heap_capacity"); size != settings.end()) {
        const auto bytes = size->is_number_unsigned() ? size->get<std::uint64_t>() : 0;
        if (bytes == 0 || bytes > runtime::kMaxHeapSize || bytes % runtime::kHeapGranularity != 0) {
            Invalid("runtime heap_capacity must be 2 MiB aligned and between 2 MiB and 4 GiB");
        }
        options.heap_capacity = bytes;
    }
    if (const auto size = settings.find("system_resource_size"); size != settings.end()) {
        if (!size->is_number_unsigned() || *size > runtime::kMaxSystemResourceSize ||
            size->get<std::uint64_t>() % runtime::kBootStackPageSize != 0) {
            Invalid("runtime system_resource_size must be page aligned and at most 510 MiB");
        }
        options.system_resource_size = size->get<std::uint64_t>();
    }
    if (const auto limit = settings.find("max_blocks"); limit != settings.end()) {
        if (!limit->is_number_unsigned()) {
            Invalid("runtime max_blocks must be an unsigned integer");
        }
        options.max_blocks = limit->get<std::uint64_t>();
    }
    if (const auto init = settings.find("run_main_initializers"); init != settings.end()) {
        if (!init->is_boolean()) {
            Invalid("runtime run_main_initializers must be a boolean");
        }
        options.run_main_initializers = init->get<bool>();
    }
    if (const auto relocate = settings.find("apply_main_relocations"); relocate != settings.end()) {
        if (!relocate->is_boolean()) {
            Invalid("runtime apply_main_relocations must be a boolean");
        }
        options.apply_main_relocations = relocate->get<bool>();
    }
    if (const auto rtld = settings.find("boot_rtld"); rtld != settings.end()) {
        if (!rtld->is_boolean()) {
            Invalid("runtime boot_rtld must be a boolean");
        }
        options.boot_rtld = rtld->get<bool>();
    }
    if (const auto thread = settings.find("main_thread_handle"); thread != settings.end()) {
        if (!thread->is_number_unsigned() || *thread >= runtime::kCurrentThreadHandle) {
            Invalid("runtime main_thread_handle must be an unsigned integer below the pseudo-handle range");
        }
        options.main_thread_handle = thread->get<std::uint32_t>();
    }
    return options;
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
        CheckFields(metadata, {"build_id", "sha256", "entry", "fallback_on_unsupported", "lift"}, "module");
        const auto fallback = metadata.find("fallback_on_unsupported");
        if (fallback != metadata.end() && !fallback->is_boolean()) {
            Invalid("module fallback_on_unsupported must be a boolean");
        }
        const auto mode = metadata.contains("lift") ? ReadString(metadata, "lift") : "all";
        if (mode != "all" && mode != "selected") {
            Invalid("module lift must be 'all' or 'selected'");
        }
        parsed.try_emplace(name, PortRevision{
            .build_id = ReadHex<32>(metadata, "build_id"),
            .sha256 = ReadHex<32>(metadata, "sha256"),
            .entries = {},
            .hooks = {},
            .takeovers = {},
            .entry = metadata.contains("entry") ? std::optional{ReadAddress(metadata, "entry")} : std::nullopt,
            .module = name,
            .fallback_on_unsupported = fallback != metadata.end() && fallback->get<bool>(),
            .analysis = {.discover_entries = mode == "all"},
        });
    }
    ReadBindings(revision, "hooks", parsed, &PortRevision::hooks);
    ReadBindings(revision, "takeovers", parsed, &PortRevision::takeovers);
    ReadPatches(revision, parsed);
    ReadAnalysisHints(revision, parsed);
    if (const auto runtime = revision.find("runtime"); runtime != revision.end()) {
        const auto settings = ReadRuntime(*runtime);
        if (settings.boot_rtld && (!parsed.contains("rtld") || settings.main_thread_handle == 0)) {
            Invalid("runtime boot_rtld requires an rtld module and a nonzero main thread handle");
        }
        parsed.at("main").runtime = settings;
    }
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
        CheckFields(revision, {"version", "modules", "entries", "hooks", "takeovers",
                               "patches", "data_ranges", "jump_tables", "runtime"}, "revision");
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
