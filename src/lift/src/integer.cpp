// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/lift/integer.h"

#include "biwa/a64/lowering.h"

namespace biwa::lift {

std::optional<std::string> EmitInteger(a64::Op op, std::uint32_t word, std::uint64_t address, std::string_view indent, std::string_view pc_base) {
    a64::CallWriter writer;
    writer.pc_base = pc_base;
    if (a64::Lower(writer, op, word, address) != a64::Lowered::kDone) {
        return std::nullopt;
    }
    std::string source;
    std::string_view statements = writer.text;
    while (!statements.empty()) {
        const auto end = statements.find('\n');
        source += indent;
        source += statements.substr(0, end);
        source += '\n';
        statements.remove_prefix(end == std::string_view::npos ? statements.size() : end + 1);
    }
    return source;
}

}  // namespace biwa::lift
