// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/lift/integer.h"

#include "biwa/a64/lowering.h"

namespace biwa::lift {

bool IsIntegerOp(a64::Op op) {
    using a64::Op;
    switch (op) {
        case Op::ADD_imm:
        case Op::ADDS_imm:
        case Op::SUB_imm:
        case Op::SUBS_imm:
        case Op::MOVN:
        case Op::MOVZ:
        case Op::MOVK:
            return true;
        default:
            return false;
    }
}

std::optional<std::string> EmitInteger(a64::Op op, std::uint32_t word, std::uint64_t address, std::string_view indent) {
    a64::CallWriter writer;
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
