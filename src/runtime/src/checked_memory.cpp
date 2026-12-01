// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/module.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "biwa/a64/lowering.h"

namespace {

using biwa::a64::RegisterBackend;

struct CheckedMemoryBackend : RegisterBackend {
    BiwaNsoContext& context;
    BiwaNsoResult result = BIWA_NSO_OK;

    Value Load(Value address, unsigned size, unsigned opc) {
        std::uint64_t bits = 0;
        Read(address.bits, &bits, std::size_t{1} << size);
        return {sem_extend_loaded(bits, size, opc)};
    }

    void Store(Value address, unsigned size, Value value) {
        Write(address.bits, &value.bits, std::size_t{1} << size);
    }

    std::array<Value, 2> LoadPair(Value address, unsigned size, unsigned opc) {
        const auto bytes = std::size_t{1} << size;
        std::array<std::byte, 16> data{};
        Read(address.bits, data.data(), 2 * bytes);
        std::uint64_t low = 0;
        std::uint64_t high = 0;
        std::memcpy(&low, data.data(), bytes);
        std::memcpy(&high, data.data() + bytes, bytes);
        return {{Value{sem_extend_loaded(low, size, opc)}, Value{sem_extend_loaded(high, size, opc)}}};
    }

    void StorePair(Value address, unsigned size, Value low, Value high) {
        const auto bytes = std::size_t{1} << size;
        std::array<std::byte, 16> data{};
        std::memcpy(data.data(), &low.bits, bytes);
        std::memcpy(data.data() + bytes, &high.bits, bytes);
        Write(address.bits, data.data(), 2 * bytes);
    }

    void WriteX(unsigned reg, Value value) const {
        if (result == BIWA_NSO_OK) {
            RegisterBackend::WriteX(reg, value);
        }
    }

    void WriteXsp(unsigned reg, Value value) const {
        if (result == BIWA_NSO_OK) {
            RegisterBackend::WriteXsp(reg, value);
        }
    }

    void Read(std::uint64_t address, void* data, std::size_t size) {
        if (size - 1 > UINT64_MAX - address || !context.read ||
            !context.read(context.state, address, data, size)) {
            Fault(address);
        }
    }

    void Write(std::uint64_t address, const void* data, std::size_t size) {
        if (size - 1 > UINT64_MAX - address || !context.write ||
            !context.write(context.state, address, data, size)) {
            Fault(address);
        }
    }

    void Fault(std::uint64_t address) {
        context.fault_address = address;
        result = BIWA_NSO_MEMORY_FAULT;
    }
};

}  // namespace

extern "C" bool biwa_nso_is_load_store(std::uint32_t word) {
    const auto op = biwa::a64::Decode(word);
    return op && biwa::a64::ClassifyGeneralMemory(*op) != biwa::a64::GeneralMemoryForm::kOther;
}

extern "C" BiwaNsoResult biwa_nso_load_store(BiwaCpu* cpu, BiwaNsoContext* context, std::uint32_t word) {
    const auto op = biwa::a64::Decode(word);
    CheckedMemoryBackend backend{{cpu}, *context};
    if (!op || biwa::a64::LowerMemory(backend, *op, word, cpu->pc) != biwa::a64::Lowered::kDone) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    return backend.result;
}
