// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/core/json.h"

#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/file.h"

namespace biwa {

Result<Json> ReadJson(const std::filesystem::path& path) {
    Result<std::string> text = ReadFileText(path);
    if (!text) {
        return std::unexpected(std::move(text).error());
    }
    try {
        std::vector<std::set<std::string>> keys;
        bool duplicate = false;
        auto unique_keys = [&](int, Json::parse_event_t event, const Json& value) {
            switch (event) {
                case Json::parse_event_t::object_start:
                    keys.emplace_back();
                    break;
                case Json::parse_event_t::key:
                    duplicate |= !keys.back().insert(value.get_ref<const std::string&>()).second;
                    break;
                case Json::parse_event_t::object_end:
                    keys.pop_back();
                    break;
                default:
                    break;
            }
            return true;
        };
        Json parsed = Json::parse(*text, unique_keys);
        if (duplicate) {
            return Fail(Errc::kCorrupt, "JSON contains a duplicate object key");
        }
        return parsed;
    } catch (const Json::parse_error& e) {
        const std::u8string name = path.u8string();
        return Failf(Errc::kCorrupt, "{} is not valid JSON (byte {}): {}", std::string(name.begin(), name.end()),
                     e.byte, e.what());
    }
}

Status WriteJson(const std::filesystem::path& path, const Json& value) {
    std::string text;
    try {
        text = value.dump(2, ' ', false, Json::error_handler_t::strict);
    } catch (const Json::type_error& e) {
        return Failf(Errc::kInvalidArgument, "cannot write JSON: {}", e.what());
    }
    text.push_back('\n');
    return WriteFileAtomic(path, std::as_bytes(std::span(text)));
}

}  // namespace biwa
