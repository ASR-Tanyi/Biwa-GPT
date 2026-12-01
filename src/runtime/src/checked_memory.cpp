// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/module.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "biwa/a64/lowering.h"

namespace {

using biwa::a64::OrderedMemoryForm;
using biwa::a64::RegisterBackend;

struct OrderedAccess {
    std::uint64_t address;
    unsigned reg;
    unsigned second_reg;
    unsigned status_reg;
    unsigned bytes;
    bool pair;
    bool exclusive;

    unsigned Size() const { return pair ? 2 * bytes : bytes; }
};

std::uint64_t ReadRegisterValue(const std::byte* data, unsigned size) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, data, size);
    return bits;
}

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
        const auto bytes = 1u << size;
        std::array<std::byte, 16> data{};
        Read(address.bits, data.data(), 2 * bytes);
        return {{Value{sem_extend_loaded(ReadRegisterValue(data.data(), bytes), size, opc)},
                 Value{sem_extend_loaded(ReadRegisterValue(data.data() + bytes, bytes), size, opc)}}};
    }

    void StorePair(Value address, unsigned size, Value low, Value high) {
        const auto bytes = std::size_t{1} << size;
        std::array<std::byte, 16> data{};
        std::memcpy(data.data(), &low.bits, bytes);
        std::memcpy(data.data() + bytes, &high.bits, bytes);
        Write(address.bits, data.data(), 2 * bytes);
    }

    BiwaNsoResult ExecuteOrdered(OrderedMemoryForm form, std::uint32_t word) {
        if (form == OrderedMemoryForm::kClearExclusive) {
            sem_clrex(cpu);
            return BIWA_NSO_OK;
        }
        const bool pair = form == OrderedMemoryForm::kLoadExclusivePair ||
                          form == OrderedMemoryForm::kStoreExclusivePair;
        const OrderedAccess access{
            .address = ReadXsp((word >> 5) & 31).bits,
            .reg = word & 31,
            .second_reg = (word >> 10) & 31,
            .status_reg = (word >> 16) & 31,
            .bytes = 1u << (word >> 30),
            .pair = pair,
            .exclusive = form != OrderedMemoryForm::kLoadAcquire && form != OrderedMemoryForm::kStoreRelease,
        };
        // Ordered forms require natural alignment. That also prevents their byte spans from wrapping.
        if (!sem_is_aligned(access.address, access.Size())) {
            if (access.exclusive) {
                sem_clrex(cpu);
            }
            Fault(access.address);
            return result;
        }

        switch (form) {
            case OrderedMemoryForm::kLoadAcquire:
            case OrderedMemoryForm::kLoadExclusive:
            case OrderedMemoryForm::kLoadExclusivePair:
                return LoadOrdered(access);
            case OrderedMemoryForm::kStoreRelease:
            case OrderedMemoryForm::kStoreExclusive:
            case OrderedMemoryForm::kStoreExclusivePair:
                return StoreOrdered(access);
            default:
                return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
        }
    }

    BiwaNsoResult LoadOrdered(const OrderedAccess& access) {
        std::array<std::byte, 16> data{};
        if (access.exclusive) {
            if (!context.read_exclusive) {
                return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
            }
            if (!context.read_exclusive(context.state, access.address, data.data(), access.Size())) {
                sem_clrex(cpu);
                Fault(access.address);
                return result;
            }
        } else {
            Read(access.address, data.data(), access.Size());
        }

        const auto low = ReadRegisterValue(data.data(), access.bytes);
        const auto high = access.pair ? ReadRegisterValue(data.data() + access.bytes, access.bytes) : 0;
        if (access.exclusive) {
            sem_monitor_set(cpu, access.address, access.Size(), low, high);
        }
        WriteX(access.reg, {low});
        if (access.pair) {
            WriteX(access.second_reg, {high});
        }
        return result;
    }

    BiwaNsoResult StoreOrdered(const OrderedAccess& access) {
        const auto low = ReadX(access.reg).bits;
        if (!access.exclusive) {
            Write(access.address, &low, access.bytes);
            return result;
        }
        if (!context.write_exclusive) {
            return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
        }
        if (!sem_monitor_take(cpu, access.address, access.Size())) {
            WriteX(access.status_reg, {1});
            return result;
        }

        std::array<std::byte, 16> data{};
        std::memcpy(data.data(), &low, access.bytes);
        if (access.pair) {
            const auto high = ReadX(access.second_reg).bits;
            std::memcpy(data.data() + access.bytes, &high, access.bytes);
        }
        bool stored = false;
        if (!context.write_exclusive(context.state, access.address, data.data(), access.Size(), &stored)) {
            Fault(access.address);
        }
        WriteX(access.status_reg, {stored ? 0u : 1u});
        return result;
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
    return op && biwa::a64::IsCheckedMemory(*op);
}

extern "C" BiwaNsoResult biwa_nso_load_store(BiwaCpu* cpu, BiwaNsoContext* context, std::uint32_t word) {
    const auto op = biwa::a64::Decode(word);
    if (!op) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    CheckedMemoryBackend backend{{cpu}, *context};
    const auto ordered = biwa::a64::ClassifyOrderedMemory(*op);
    if (ordered != OrderedMemoryForm::kOther) {
        return backend.ExecuteOrdered(ordered, word);
    }
    if (biwa::a64::LowerMemory(backend, *op, word, cpu->pc) != biwa::a64::Lowered::kDone) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    return backend.result;
}
