// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/lift/emitter.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <stdexcept>

#include "biwa/lift/integer.h"
#include "biwa/runtime/module.h"

namespace biwa::lift {
namespace {

using a64::Op;

constexpr std::string_view kIndent = "            ";

struct Plan {
    std::string_view module;
    std::map<std::uint64_t, std::uint32_t> words;
    std::map<std::uint64_t, std::uint64_t> owners;  // block offset to one of its guest functions
};

std::string Address(std::uint64_t address) {
    return std::format("UINT64_C({:#x})", address);
}

std::string GuestPc(std::uint64_t offset) {
    return "ctx->base + " + Address(offset);
}

std::string Bytes(const Sha256Digest& bytes) {
    std::string result;
    for (const auto byte : bytes) {
        result += std::format("0x{:02x}, ", byte);
    }
    return result;
}

Plan MakePlan(const Module& module, const Analysis& analysis, std::string_view name) {
    Plan plan{.module = name};
    for (const auto& function : analysis.functions) {
        for (const auto& block : function.blocks) {
            plan.owners.try_emplace(block.begin, function.entry);
            for (auto pc = block.begin; pc < block.end; pc += 4) {
                std::uint32_t word = 0;
                std::memcpy(&word, module.image.data() + pc, sizeof(word));
                plan.words.try_emplace(pc, word);
                const auto op = a64::Decode(word);
                if ((op == Op::BL || op == Op::BLR || op == Op::SVC) && pc + 4 < block.end) {
                    plan.owners.try_emplace(pc + 4, function.entry);
                }
            }
        }
        if (!function.blocks.empty()) {
            plan.owners.insert_or_assign(function.entry, function.entry);
        }
    }
    return plan;
}

void CheckTarget(const Plan& plan, std::uint64_t pc, std::uint64_t target) {
    if (!plan.owners.contains(target)) {
        throw std::runtime_error(std::format("no compiled block for {}+{:#x} from {}+{:#x}", plan.module, target, plan.module, pc));
    }
}

std::uint64_t BranchTarget(Op op, std::uint32_t word, std::uint64_t pc, unsigned bits) {
    const auto imm = std::uint64_t{a64::Field(op, word, 'i')};
    const auto sign = UINT64_C(1) << (bits - 1);
    return pc + ((imm ^ sign) - sign) * 4;
}

std::string EmitConditional(Op op, std::uint32_t word, std::uint64_t pc, const Plan& plan) {
    const auto field = [=](char c) { return a64::Field(op, word, c); };
    const bool bit_test = op == Op::TBZ || op == Op::TBNZ;
    const auto target = BranchTarget(op, word, pc, bit_test ? 14 : 19);
    const auto next = pc + 4;
    CheckTarget(plan, pc, target);
    CheckTarget(plan, pc, next);
    std::string condition;
    if (op == Op::B_cond) {
        condition = std::format("sem_condition_holds(c->nzcv, {})", field('c'));
    } else if (bit_test) {
        condition = std::format("{}sem_bit_is_zero(c, {}, {})", op == Op::TBNZ ? "!" : "", field('t'), field('b'));
    } else {
        condition = std::format("{}sem_is_zero(c, {}, {})", op == Op::CBNZ ? "!" : "",
                                field('z') ? "true" : "false", field('t'));
    }
    return std::format("{}c->pc = {} ? {} : {};\n", kIndent, condition, GuestPc(target), GuestPc(next));
}

std::optional<std::string> EmitTransfer(Op op, std::uint32_t word, std::uint64_t pc, const Plan& plan) {
    switch (op) {
        case Op::BL:
        case Op::B_uncond: {
            const auto target = BranchTarget(op, word, pc, 26);
            CheckTarget(plan, pc, target);
            std::string code;
            if (op == Op::BL) {
                CheckTarget(plan, pc, pc + 4);
                code = std::format("{}c->x[30] = {};\n", kIndent, GuestPc(pc + 4));
            }
            return code + std::format("{}c->pc = {};\n", kIndent, GuestPc(target));
        }
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
        case Op::TBZ:
        case Op::TBNZ:
            return EmitConditional(op, word, pc, plan);
        case Op::BR:
        case Op::BLR:
        case Op::RET: {
            // BLR X30 must read its target before updating X30 with the return address.
            auto code = std::format("{}c->pc = sem_x(c, {});\n", kIndent, a64::Field(op, word, 'n'));
            if (op == Op::BLR) {
                CheckTarget(plan, pc, pc + 4);
                code += std::format("{}c->x[30] = {};\n", kIndent, GuestPc(pc + 4));
            }
            return code;
        }
        default:
            return std::nullopt;
    }
}

std::string EmitCallback(const PortBinding& binding, std::uint64_t offset) {
    if (!binding.with_context) {
        return std::format("{}{}(c);\n", kIndent, binding.callback);
    }
    return std::format(
        "{}const BiwaNsoResult callback_{:x} = {}(c, ctx);\n"
        "{}if (callback_{:x} != BIWA_NSO_OK) return callback_{:x};\n",
        kIndent, offset, binding.callback, kIndent, offset, offset);
}

std::string EmitBlock(std::uint64_t start, const Plan& plan, const PortRevision& port) {
    auto source = std::format("        case {}: {{\n", Address(start));
    if (const auto takeover = port.takeovers.find(start); takeover != port.takeovers.end()) {
        return source + EmitCallback(takeover->second, start) +
               std::format("{}c->pc = c->x[30];\n{}return BIWA_NSO_OK;\n        }}\n", kIndent, kIndent);
    }
    for (auto pc = start;; pc += 4) {
        const auto word = plan.words.at(pc);
        if (const auto hook = port.hooks.find(pc); hook != port.hooks.end()) {
            source += std::format("{}c->pc = {};\n", kIndent, GuestPc(pc));
            source += EmitCallback(hook->second, pc);
            source += std::format("{}c->pc = {};\n", kIndent, GuestPc(pc));
        }
        const auto op = a64::Decode(word);
        if (op) {
            if (const auto transfer = EmitTransfer(*op, word, pc, plan)) {
                source += *transfer;
                break;
            }
        }
        if (op == Op::SVC) {
            source += std::format("{}c->pc = {};\n{}return biwa_nso_svc(c, ctx, {});\n        }}\n",
                                  kIndent, GuestPc(pc), kIndent, a64::Field(*op, word, 'i'));
            return source;
        }
        if (op && a64::IsCheckedMemory(*op)) {
            source += std::format(
                "{}c->pc = {};\n"
                "{}const BiwaNsoResult access_{:x} = biwa_nso_load_store(c, ctx, UINT32_C({:#x}));\n"
                "{}if (access_{:x} != BIWA_NSO_OK) return access_{:x};\n",
                kIndent, GuestPc(pc), kIndent, pc, word, kIndent, pc, pc);
        } else if (word != 0xd503201f) {  // NOP
            const auto code = op ? EmitInteger(*op, word, pc, kIndent, "ctx->base")
                                 : std::unexpected(IntegerEmitError::kUnsupported);
            if (!code) {
                const auto kind = code.error() == IntegerEmitError::kInvalidEncoding
                                      ? "invalid instruction encoding" : "unsupported instruction";
                const auto name = op ? a64::Info(*op).name : "unknown encoding";
                throw std::runtime_error(std::format("{} {:#010x} at {}+{:#x} ({})", kind, word, plan.module, pc, name));
            }
            source += *code;
        }
        if (plan.owners.contains(pc + 4) || !plan.words.contains(pc + 4)) {
            CheckTarget(plan, pc, pc + 4);
            source += std::format("{}c->pc = {};\n", kIndent, GuestPc(pc + 4));
            break;
        }
    }
    return source + std::format("{}return BIWA_NSO_OK;\n        }}\n", kIndent);
}

}  // namespace

std::string EmitModule(const Module& module, const Analysis& analysis, const PortRevision& port) {
    if (!IsPortModuleName(port.module)) {
        throw std::runtime_error("invalid generated module name");
    }
    const auto entry = port.entry.value_or(module.text.begin);
    if (std::ranges::none_of(analysis.functions, [entry](const Function& function) {
            return function.entry == entry && !function.blocks.empty();
        })) {
        auto message = std::format("no compiled entry at {}+{:#x}", port.module, entry);
        if (!port.entry) {
            message += std::format("; set modules.{}.entry if startup is at a different offset", port.module);
        }
        throw std::runtime_error(message);
    }
    const Plan plan = MakePlan(module, analysis, port.module);

    std::map<std::string, bool> callbacks;
    const auto register_callback = [&](const PortBinding& binding) {
        const auto [it, added] = callbacks.try_emplace(binding.callback, binding.with_context);
        if (!added && it->second != binding.with_context) {
            throw std::runtime_error(std::format("callback '{}' has conflicting signatures", binding.callback));
        }
    };
    for (const auto& [offset, binding] : port.hooks) {
        if (!plan.words.contains(offset)) {
            throw std::runtime_error(std::format("hook at {}+{:#x} is outside discovered code", port.module, offset));
        }
        register_callback(binding);
    }
    for (const auto& [offset, binding] : port.takeovers) {
        if (!plan.owners.contains(offset) ||
            std::ranges::none_of(analysis.functions, [=](const Function& fn) { return fn.entry == offset; })) {
            throw std::runtime_error(std::format("takeover at {}+{:#x} is not a discovered function entry",
                                                 port.module, offset));
        }
        register_callback(binding);
    }
    std::string source =
        "/* Generated by Biwa. */\n"
        "#include \"biwa/a64/a64_sem.h\"\n"
        "#include \"biwa/runtime/module.h\"\n\n";
    for (const auto& [callback, with_context] : callbacks) {
        if (with_context) {
            source += std::format("extern BiwaNsoResult {}(BiwaCpu*, BiwaNsoContext*);\n", callback);
        } else {
            source += std::format("extern void {}(BiwaCpu*);\n", callback);
        }
    }
    source += '\n';

    std::map<std::uint64_t, std::string> functions;
    for (const auto& [offset, owner] : plan.owners) {
        functions[owner] += EmitBlock(offset, plan, port);
    }
    for (const auto& [offset, blocks] : functions) {
        source += std::format("static BiwaNsoResult fn_{:x}(BiwaCpu* c, BiwaNsoContext* ctx) {{\n"
                              "    switch (c->pc - ctx->base) {{\n{}    }}\n"
                              "    return BIWA_NSO_MISSING_BLOCK;\n}}\n\n",
                              offset, blocks);
    }
    source += "static const BiwaNsoBlock blocks[] = {\n";
    for (const auto& [offset, owner] : plan.owners) {
        source += std::format("    {{{}, fn_{:x}}},\n", Address(offset), owner);
    }
    const auto suffix = port.module == "main" ? std::string{} : "_" + port.module;
    source += std::format(
        "}};\n\n"
        "const BiwaNsoProgram biwa_nso_program{} = {{\n"
        "    .entry = {},\n"
        "    .text_size = {},\n"
        "    .blocks = blocks,\n"
        "    .block_count = sizeof(blocks) / sizeof(blocks[0]),\n"
        "    .build_id = {{{}}},\n"
        "    .sha256 = {{{}}},\n"
        "}};\n", suffix, Address(entry), Address(module.text.end), Bytes(port.build_id), Bytes(port.sha256));
    return source;
}

}  // namespace biwa::lift
