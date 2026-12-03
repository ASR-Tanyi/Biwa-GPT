// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/lift/emitter.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "biwa/lift/integer.h"
#include "biwa/runtime/module.h"

namespace biwa::lift {
namespace {

using a64::Op;

constexpr std::string_view kIndent = "    ";

struct Plan {
    const Module& image;
    std::string_view module;
    std::uint64_t chunk_size;
    std::vector<Range> coverage;
    std::map<std::uint64_t, std::uint64_t> owners;  // block offset to one of its guest functions
    std::set<std::uint64_t> resume;
    std::map<std::uint64_t, std::set<std::uint64_t>> calls;  // source chunk to direct call targets

    std::uint64_t Chunk(std::uint64_t offset) const {
        return chunk_size ? offset - offset % chunk_size : 0;
    }

    std::uint64_t CoveredThrough(std::uint64_t offset) const {
        const auto next = std::ranges::upper_bound(coverage, offset, {}, &Range::begin);
        if (next == coverage.begin() || !std::prev(next)->Contains(offset)) {
            return offset;
        }
        return std::prev(next)->end;
    }

    std::uint32_t Word(std::uint64_t offset) const {
        std::uint32_t word;
        std::memcpy(&word, image.image.data() + offset, sizeof(word));
        return word;
    }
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

std::uint64_t BranchTarget(Op op, std::uint32_t word, std::uint64_t pc, unsigned bits) {
    const auto imm = std::uint64_t{a64::Field(op, word, 'i')};
    const auto sign = UINT64_C(1) << (bits - 1);
    return pc + ((imm ^ sign) - sign) * 4;
}

std::string FunctionName(const Plan& plan, std::uint64_t chunk, std::uint64_t owner) {
    return std::format("biwa_nso_fn_{}_b{:x}_f{:x}", plan.module, chunk, owner);
}

Plan MakePlan(const Module& module, const Analysis& analysis, std::string_view name, std::uint64_t chunk_size) {
    Plan plan{.image = module, .module = name, .chunk_size = chunk_size};
    plan.resume.insert(module.landing_pads.begin(), module.landing_pads.end());
    std::vector<Range> ranges;
    for (const auto& function : analysis.functions) {
        for (const auto& block : function.blocks) {
            ranges.push_back({block.begin, block.end});
            plan.owners.try_emplace(block.begin, function.entry);
            for (auto pc = block.begin; pc < block.end; pc += 4) {
                if (chunk_size && pc % chunk_size == 0) {
                    plan.owners.try_emplace(pc, function.entry);
                }
                const auto word = plan.Word(pc);
                const auto op = a64::Decode(word);
                if (op == Op::BL || op == Op::BLR) {
                    plan.resume.insert(pc + 4);
                }
                if (op == Op::BL) {
                    plan.calls[plan.Chunk(pc)].insert(BranchTarget(*op, word, pc, 26));
                }
                if ((op == Op::BL || op == Op::BLR || op == Op::SVC) && pc + 4 < block.end) {
                    plan.owners.try_emplace(pc + 4, function.entry);
                }
            }
        }
        if (!function.blocks.empty()) {
            plan.owners.insert_or_assign(function.entry, function.entry);
        }
    }
    std::ranges::sort(ranges, {}, &Range::begin);
    for (const auto& range : ranges) {
        if (plan.coverage.empty() || plan.coverage.back().end < range.begin) {
            plan.coverage.push_back(range);
        } else {
            plan.coverage.back().end = std::max(plan.coverage.back().end, range.end);
        }
    }
    return plan;
}

std::string TailJump(std::string_view indent = kIndent) {
    return std::format("{}[[clang::musttail]] return rt_jump(c, ret);\n", indent);
}

std::string EmitJump(const Plan& plan, std::uint64_t start, std::uint64_t target, std::string_view indent = kIndent) {
    const auto destination = plan.owners.find(target);
    if (destination != plan.owners.end() && destination->second == plan.owners.at(start) &&
        plan.Chunk(start) == plan.Chunk(target)) {
        return std::format(
            "{}if (!biwa_nso_next_block(ctx)) {{\n"
            "{}    c->pc = {};\n"
            "{}    return BIWA_NSO_BLOCK_LIMIT;\n"
            "{}}}\n"
            "{}goto block_{:x};\n", indent, indent, GuestPc(target), indent, indent, indent, target);
    }
    return std::format("{}c->pc = {};\n", indent, GuestPc(target)) + TailJump(indent);
}

std::string EmitConditional(Op op, std::uint32_t word, std::uint64_t pc, const Plan& plan, std::uint64_t start) {
    const auto field = [=](char c) { return a64::Field(op, word, c); };
    const bool bit_test = op == Op::TBZ || op == Op::TBNZ;
    const auto target = BranchTarget(op, word, pc, bit_test ? 14 : 19);
    const auto next = pc + 4;
    std::string condition;
    if (op == Op::B_cond) {
        condition = std::format("sem_condition_holds(c->nzcv, {})", field('c'));
    } else if (bit_test) {
        condition = std::format("{}sem_bit_is_zero(c, {}, {})", op == Op::TBNZ ? "!" : "", field('t'), field('b'));
    } else {
        condition = std::format("{}sem_is_zero(c, {}, {})", op == Op::CBNZ ? "!" : "",
                                field('z') ? "true" : "false", field('t'));
    }
    return std::format("{}if ({}) {{\n{}{}}}\n{}", kIndent, condition,
                       EmitJump(plan, start, target, "        "), kIndent, EmitJump(plan, start, next));
}

std::string EmitCall(Op op, std::uint32_t word, std::uint64_t pc, const Plan& plan, std::uint64_t start) {
    std::string code;
    std::string callee = "rt_jump";
    if (op == Op::BL) {
        const auto target = BranchTarget(op, word, pc, 26);
        code = std::format("    c->pc = {};\n", GuestPc(target));
        if (const auto dest = plan.owners.find(target); dest != plan.owners.end()) {
            callee = FunctionName(plan, plan.Chunk(target), dest->second);
        }
    } else {
        // BLR X30 must read its target before updating the link register.
        code = std::format("    c->pc = sem_x(c, {});\n", a64::Field(op, word, 'n'));
    }
    code += std::format("    c->x[30] = {};\n", GuestPc(pc + 4));
    code += "    const uint64_t next_pc = c->x[30];\n"
            "    const uint64_t call_sp = c->sp;\n"
            "    const uint64_t caller_base = ctx->base;\n"
            "    if (!biwa_nso_push_call(c)) return BIWA_NSO_TRANSFER;\n";
    if (callee != "rt_jump") {
        code += "    if (!biwa_nso_next_block(ctx)) {\n"
                "        biwa_nso_pop_call(c);\n"
                "        return BIWA_NSO_BLOCK_LIMIT;\n"
                "    }\n";
    }
    code += std::format("    const BiwaNsoResult result = {}(c, next_pc);\n", callee);
    code += "    biwa_nso_pop_call(c);\n"
            "    if (result != BIWA_NSO_OK) return result;\n"
            "    if (c->pc != next_pc || c->sp != call_sp) return BIWA_NSO_TRANSFER;\n"
            "    ctx->base = caller_base;\n";
    return code + EmitJump(plan, start, pc + 4);
}

std::optional<std::string> EmitTransfer(Op op, std::uint32_t word, std::uint64_t pc, const Plan& plan,
                                        std::uint64_t start) {
    switch (op) {
        case Op::BL:
        case Op::BLR:
            return EmitCall(op, word, pc, plan, start);
        case Op::B_uncond:
            return EmitJump(plan, start, BranchTarget(op, word, pc, 26));
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
        case Op::TBZ:
        case Op::TBNZ:
            return EmitConditional(op, word, pc, plan, start);
        case Op::BR:
        case Op::RET: {
            auto code = std::format("{}c->pc = sem_x(c, {});\n", kIndent, a64::Field(op, word, 'n'));
            if (op == Op::RET) {
                code += "    if (c->pc == ret) return BIWA_NSO_OK;\n";
            }
            return code + TailJump();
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
    auto source = std::format("block_{:x}: {{\n", start);
    if (const auto takeover = port.takeovers.find(start); takeover != port.takeovers.end()) {
        return source + EmitCallback(takeover->second, start) +
               "    c->pc = c->x[30];\n    if (c->pc == ret) return BIWA_NSO_OK;\n" + TailJump() + "}\n";
    }
    const auto next_block = plan.owners.upper_bound(start);
    const auto covered_end = plan.CoveredThrough(start);
    const auto end = next_block == plan.owners.end() ? covered_end : std::min(covered_end, next_block->first);
    for (auto pc = start; pc < end; pc += 4) {
        const auto word = plan.Word(pc);
        if (const auto hook = port.hooks.find(pc); hook != port.hooks.end()) {
            source += std::format("{}c->pc = {};\n", kIndent, GuestPc(pc));
            source += EmitCallback(hook->second, pc);
            source += std::format("{}c->pc = {};\n", kIndent, GuestPc(pc));
        }
        const auto op = a64::Decode(word);
        if (op) {
            if (const auto transfer = EmitTransfer(*op, word, pc, plan, start)) {
                return source + *transfer + "}\n";
            }
        }
        if (op == Op::SVC) {
            source += std::format("    c->pc = {};\n"
                                  "    const BiwaNsoResult result = biwa_nso_svc(c, ctx, {});\n"
                                  "    if (result != BIWA_NSO_OK) return result;\n"
                                  "    if (c->pc != {}) {{\n",
                                  GuestPc(pc), a64::Field(*op, word, 'i'), GuestPc(pc + 4));
            return source + TailJump("        ") + "    }\n" + EmitJump(plan, start, pc + 4) + "}\n";
        }
        if (op == Op::MRS && a64::ReadsSystemCounter(word)) {
            source += std::format(
                "{}if (!biwa_nso_read_counter(c, ctx, {})) {{\n"
                "{}    c->pc = {};\n"
                "{}    return BIWA_NSO_UNSUPPORTED_INSTRUCTION;\n"
                "{}}}\n",
                kIndent, word & 31, kIndent, GuestPc(pc), kIndent, kIndent);
            continue;
        }
        if (word != 0xd503201f) {  // NOP
            const bool memory = op && a64::IsCheckedMemory(*op);
            const auto code = !op ? std::expected<std::string, IntegerEmitError>(std::unexpected(IntegerEmitError::kUnsupported))
                            : memory ? EmitMemory(*op, word, pc, "        ")
                                     : EmitInteger(*op, word, pc, kIndent, "ctx->base");
            if (!code) {
                if (code.error() == IntegerEmitError::kUnsupported && port.fallback_on_unsupported) {
                    return source + std::format(
                        "{}c->pc = {};\n"
                        "{}const BiwaNsoResult result = ctx->fallback ? ctx->fallback(c, ctx, true) : BIWA_NSO_UNSUPPORTED_INSTRUCTION;\n"
                        "{}if (result != BIWA_NSO_OK) return result;\n",
                        kIndent, GuestPc(pc), kIndent, kIndent) + TailJump() + "}\n";
                }
                const auto kind = code.error() == IntegerEmitError::kInvalidEncoding
                                      ? "invalid instruction encoding" : "unsupported instruction";
                const auto name = op ? a64::Info(*op).name : "unknown encoding";
                throw std::runtime_error(std::format("{} {:#010x} at {}+{:#x} ({})", kind, word, plan.module, pc, name));
            }
            source += memory && !code->empty() ? "    {\n" + *code + "    }\n" : *code;
        }
    }
    return source + EmitJump(plan, start, end) + "}\n";
}

std::string Emit(const Module& module, const Analysis& analysis, const PortRevision& port,
                 const ChunkSink& write_chunk, std::uint64_t chunk_size) {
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
    const Plan plan = MakePlan(module, analysis, port.module, chunk_size);

    std::map<std::string, bool> callbacks;
    std::map<std::uint64_t, std::map<std::string, bool>> chunk_callbacks;
    const auto register_callback = [&](std::uint64_t offset, const PortBinding& binding) {
        const auto [it, added] = callbacks.try_emplace(binding.callback, binding.with_context);
        if (!added && it->second != binding.with_context) {
            throw std::runtime_error(std::format("callback '{}' has conflicting signatures", binding.callback));
        }
        chunk_callbacks[plan.Chunk(offset)].try_emplace(binding.callback, binding.with_context);
    };
    for (const auto& [offset, binding] : port.hooks) {
        if (offset % 4 != 0 || plan.CoveredThrough(offset) == offset) {
            throw std::runtime_error(std::format("hook at {}+{:#x} is outside discovered code", port.module, offset));
        }
        register_callback(offset, binding);
    }
    for (const auto& [offset, binding] : port.takeovers) {
        if (!plan.owners.contains(offset) ||
            std::ranges::none_of(analysis.functions, [=](const Function& fn) { return fn.entry == offset; })) {
            throw std::runtime_error(std::format("takeover at {}+{:#x} is not a discovered function entry",
                                                 port.module, offset));
        }
        register_callback(offset, binding);
    }

    std::map<std::uint64_t, std::map<std::uint64_t, std::vector<std::uint64_t>>> chunks;
    for (const auto& [offset, owner] : plan.owners) {
        chunks[plan.Chunk(offset)][owner].push_back(offset);
    }
    const auto preamble = std::string(kGeneratedCHeader) +
        "#include \"biwa/a64/a64_sem.h\"\n"
        "#include \"biwa/runtime/mem_access.h\"\n\n";
    std::string source = preamble;
    for (const auto& [chunk, functions] : chunks) {
        std::string body = write_chunk ? preamble : std::string{};
        for (const auto& [callback, with_context] : chunk_callbacks[chunk]) {
            body += with_context ? std::format("extern BiwaNsoResult {}(BiwaCpu*, BiwaNsoContext*);\n", callback)
                                 : std::format("extern void {}(BiwaCpu*);\n", callback);
        }
        for (const auto& [owner, offsets] : functions) {
            const auto name = FunctionName(plan, chunk, owner);
            body += std::format("{}BiwaNsoResult {}(BiwaCpu* __restrict, uint64_t);\n", write_chunk ? "" : "static ", name);
            if (write_chunk) {
                source += std::format("extern BiwaNsoResult {}(BiwaCpu* __restrict, uint64_t);\n", name);
            }
        }
        if (const auto calls = plan.calls.find(chunk); calls != plan.calls.end()) {
            std::set<std::string> external;
            for (const auto target : calls->second) {
                if (const auto dest = plan.owners.find(target); plan.Chunk(target) != chunk && dest != plan.owners.end()) {
                    external.insert(FunctionName(plan, plan.Chunk(target), dest->second));
                }
            }
            for (const auto& name : external) {
                body += std::format("extern BiwaNsoResult {}(BiwaCpu* __restrict, uint64_t);\n", name);
            }
        }
        for (const auto& [owner, offsets] : functions) {
            const auto name = FunctionName(plan, chunk, owner);
            body += std::format("\n{}BiwaNsoResult {}(BiwaCpu* __restrict c, uint64_t ret) {{\n"
                                "    BiwaNsoContext* const ctx = c->thread->context;\n"
                                "    switch (c->pc - ctx->base) {{\n", write_chunk ? "" : "static ", name);
            for (const auto offset : offsets) {
                body += std::format("        case {}: goto block_{:x};\n", Address(offset), offset);
            }
            body += "    }\n    return BIWA_NSO_MISSING_BLOCK;\n";
            for (const auto offset : offsets) {
                body += EmitBlock(offset, plan, port);
            }
            body += "}\n";
        }
        if (write_chunk) {
            write_chunk(chunk, body);
        } else {
            source += body;
        }
    }
    source += "\nstatic const BiwaNsoBlock blocks[] = {\n";
    for (const auto& [offset, owner] : plan.owners) {
        source += std::format("    {{.offset = {}, .native = {}, .resume = {}}},\n", Address(offset),
                              FunctionName(plan, plan.Chunk(offset), owner), plan.resume.contains(offset));
    }
    source += "};\n\n";
    std::string patch_fields;
    if (!port.patches.empty()) {
        source += "static const BiwaCodePatch code_patches[] = {\n";
        for (const auto& patch : port.patches) {
            source += std::format("    {{{}, UINT32_C({:#x}), UINT32_C({:#x})}},\n",
                                  Address(patch.offset), patch.expected, patch.replacement);
        }
        source += "};\n\n";
        patch_fields = "    .patches = code_patches,\n    .patch_count = sizeof(code_patches) / sizeof(code_patches[0]),\n";
    }
    const auto suffix = port.module == "main" ? std::string{} : "_" + port.module;
    source += std::format(
        "const BiwaNsoProgram biwa_nso_program{} = {{\n"
        "    .entry = {},\n"
        "    .text_size = {},\n"
        "    .blocks = blocks,\n"
        "    .block_count = sizeof(blocks) / sizeof(blocks[0]),\n"
        "    .build_id = {{{}}},\n"
        "    .sha256 = {{{}}},\n"
        "{}"
        "}};\n", suffix, Address(entry), Address(module.text.end), Bytes(port.build_id), Bytes(port.sha256), patch_fields);
    return source;
}

}  // namespace

std::string EmitModule(const Module& module, const Analysis& analysis, const PortRevision& port) {
    return Emit(module, analysis, port, {}, 0);
}

std::string EmitModuleChunks(const Module& module, const Analysis& analysis, const PortRevision& port,
                             const ChunkSink& write_chunk, std::uint64_t chunk_size) {
    if (!write_chunk || chunk_size == 0 || chunk_size % 4 != 0) {
        throw std::runtime_error("code chunks must have an instruction-aligned size and a destination");
    }
    return Emit(module, analysis, port, write_chunk, chunk_size);
}

}  // namespace biwa::lift
