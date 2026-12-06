// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/lift/integer.h"

#include "biwa/a64/lowering.h"

namespace biwa::lift {
namespace {

std::expected<std::string, IntegerEmitError> Indent(a64::Lowered lowered, std::string_view statements,
                                                    std::string_view indent) {
    if (lowered != a64::Lowered::kDone) {
        return std::unexpected(lowered == a64::Lowered::kUndefined ? IntegerEmitError::kInvalidEncoding
                                                                  : IntegerEmitError::kUnsupported);
    }
    std::string source;
    while (!statements.empty()) {
        const auto end = statements.find('\n');
        source += indent;
        source += statements.substr(0, end);
        source += '\n';
        statements.remove_prefix(end == std::string_view::npos ? statements.size() : end + 1);
    }
    return source;
}

struct MemoryWriter : a64::CallWriter {
    std::uint64_t pc;

    Value Load(const Value& address, unsigned size, unsigned opc) {
        text += "uint64_t mem_value = 0;\n";
        Access("BIWA_MEM_LOAD", address, "&mem_value", 1u << size);
        return Extend("mem_value", size, opc);
    }

    void Store(const Value& address, unsigned size, const Value& value) {
        text += std::format("const uint64_t mem_value = {};\n", value.text);
        Access("BIWA_MEM_STORE", address, "&mem_value", 1u << size);
    }

    std::array<Value, 2> LoadPair(const Value& address, unsigned size, unsigned opc) {
        text += std::format("uint{}_t mem_value[2];\n", 8u << size);
        Access("BIWA_MEM_LOAD", address, "mem_value", 2u << size);
        return {Extend("mem_value[0]", size, opc), Extend("mem_value[1]", size, opc)};
    }

    void StorePair(const Value& address, unsigned size, const Value& low, const Value& high) {
        const auto bits = 8u << size;
        text += std::format("const uint{}_t mem_value[2] = {{(uint{}_t)({}), (uint{}_t)({})}};\n",
                            bits, bits, low.text, bits, high.text);
        Access("BIWA_MEM_STORE", address, "mem_value", 2u << size);
    }

    Vector LoadV(const Value& address, unsigned bytes) {
        text += "SemVector mem_value = {0};\n";
        Access("BIWA_MEM_LOAD", address, "&mem_value", bytes);
        return {"mem_value", "SemVector"};
    }

    void StoreV(const Value& address, unsigned bytes, const Vector& value) {
        text += std::format("const SemVector mem_value = {};\n", value.text);
        Access("BIWA_MEM_STORE", address, "&mem_value", bytes);
    }

    std::array<Vector, 2> LoadPairV(const Value& address, unsigned bytes) {
        text += std::format("uint8_t mem_value[{}];\n", 2 * bytes);
        Access("BIWA_MEM_LOAD", address, "mem_value", 2 * bytes);
        return {{Vector{std::format("sem_vector_from_bytes(mem_value, {})", bytes), "SemVector"},
                 Vector{std::format("sem_vector_from_bytes(mem_value + {}, {})", bytes, bytes), "SemVector"}}};
    }

    void StorePairV(const Value& address, unsigned bytes, const Vector& low, const Vector& high) {
        text += std::format(
            "const SemVector mem_low = {}, mem_high = {};\n"
            "uint8_t mem_value[{}];\n"
            "__builtin_memcpy(mem_value, &mem_low, {});\n"
            "__builtin_memcpy(mem_value + {}, &mem_high, {});\n",
            low.text, high.text, 2 * bytes, bytes, bytes, bytes);
        Access("BIWA_MEM_STORE", address, "mem_value", 2 * bytes);
    }

    std::array<Vector, 4> LoadVectors(const Value& address, unsigned bytes, unsigned count) {
        text += std::format("uint8_t mem_value[{}];\n", count * bytes);
        Access("BIWA_MEM_LOAD", address, "mem_value", count * bytes);
        std::array<Vector, 4> values{};
        for (unsigned i = 0; i < count; ++i) {
            values[i] = {std::format("sem_vector_from_bytes(mem_value + {}, {})", i * bytes, bytes), "SemVector"};
        }
        return values;
    }

    void StoreVectors(const Value& address, unsigned bytes, unsigned count, const std::array<Vector, 4>& values) {
        text += std::format("uint8_t mem_value[{}];\n", count * bytes);
        for (unsigned i = 0; i < count; ++i) {
            text += std::format("const SemVector mem_reg{} = {};\n"
                                "__builtin_memcpy(mem_value + {}, &mem_reg{}, {});\n",
                                i, values[i].text, i * bytes, i, bytes);
        }
        Access("BIWA_MEM_STORE", address, "mem_value", count * bytes);
    }

    void Zero(const Value& address, unsigned bytes) {
        text += std::format("const uint8_t zeros[{}] = {{0}};\n", bytes);
        Access("BIWA_MEM_STORE", address, "zeros", bytes);
    }

    static Value Extend(std::string_view value, unsigned size, unsigned opc) {
        return {std::format("sem_extend_loaded({}, {}, {})", value, size, opc), "uint64_t"};
    }

    void Access(std::string_view operation, const Value& address, std::string_view buffer, unsigned size) {
        text += std::format(
            "const uint64_t mem_address = {};\n"
            "if (!{}(ctx, mem_address, {}, {})) {{\n"
            "    c->pc = {};\n"
            "    ctx->fault_address = mem_address;\n"
            "    return BIWA_NSO_MEMORY_FAULT;\n"
            "}}\n", address.text, operation, buffer, size, PcAddress(pc).text);
    }
};

}  // namespace

std::expected<std::string, IntegerEmitError> EmitInteger(a64::Op op, std::uint32_t word, std::uint64_t address,
                                                         std::string_view indent, std::string_view pc_base) {
    a64::CallWriter writer;
    writer.pc_base = pc_base;
    const auto lowered = a64::LowerRegisters(writer, op, word, address);
    return Indent(lowered, writer.text, indent);
}

std::expected<std::string, IntegerEmitError> EmitMemory(a64::Op op, std::uint32_t word, std::uint64_t address,
                                                        std::string_view indent) {
    using Form = a64::OrderedMemoryForm;
    const auto form = a64::ClassifyOrderedMemory(op);
    if (form == Form::kClearExclusive) {
        return std::format("{}biwa_nso_clear_exclusive(c, ctx);\n", indent);
    }
    if (form != Form::kOther) {
        const bool store = form == Form::kStoreRelease || form == Form::kStoreExclusive ||
                           form == Form::kStoreExclusivePair;
        const bool pair = form == Form::kLoadExclusivePair || form == Form::kStoreExclusivePair;
        const bool exclusive = form != Form::kLoadAcquire && form != Form::kStoreRelease;
        const auto flag = [](bool value) { return value ? "true" : "false"; };
        return std::format(
            "{}c->pc = ctx->base + UINT64_C({:#x});\n"
            "{}const BiwaNsoResult access = biwa_nso_ordered_access(c, ctx, {}, {}, {}, {}, {}, {}, {}, {});\n"
            "{}if (access != BIWA_NSO_OK) return access;\n",
            indent, address, indent, flag(store), flag(exclusive), flag(pair), (word >> 5) & 31, word & 31,
            (word >> 10) & 31, (word >> 16) & 31, 1u << (word >> 30), indent);
    }
    MemoryWriter writer;
    writer.pc_base = "ctx->base";
    writer.pc = address;
    const auto lowered = a64::LowerMemory(writer, op, word, address);
    return Indent(lowered, writer.text, indent);
}

}  // namespace biwa::lift
