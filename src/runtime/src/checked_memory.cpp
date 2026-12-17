// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/mem_access.h"
#include "checked_memory.h"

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

    Vector LoadV(Value address, unsigned bytes) {
        Vector value{};
        Read(address.bits, &value, bytes);
        return value;
    }

    void StoreV(Value address, unsigned bytes, Vector value) {
        Write(address.bits, &value, bytes);
    }

    std::array<Vector, 2> LoadPairV(Value address, unsigned bytes) {
        std::array<std::byte, 32> data{};
        Read(address.bits, data.data(), 2 * bytes);
        return {sem_vector_from_bytes(data.data(), bytes), sem_vector_from_bytes(data.data() + bytes, bytes)};
    }

    void StorePairV(Value address, unsigned bytes, Vector low, Vector high) {
        std::array<std::byte, 32> data;
        std::memcpy(data.data(), &low, bytes);
        std::memcpy(data.data() + bytes, &high, bytes);
        Write(address.bits, data.data(), 2 * bytes);
    }

    std::array<Vector, 4> LoadVectors(Value address, unsigned bytes, unsigned count) {
        std::array<std::byte, 64> data{};
        Read(address.bits, data.data(), count * bytes);
        std::array<Vector, 4> values{};
        for (unsigned i = 0; i < count; ++i) {
            values[i] = sem_vector_from_bytes(data.data() + i * bytes, bytes);
        }
        return values;
    }

    void StoreVectors(Value address, unsigned bytes, unsigned count, const std::array<Vector, 4>& values) {
        std::array<std::byte, 64> data;
        for (unsigned i = 0; i < count; ++i) {
            std::memcpy(data.data() + i * bytes, &values[i], bytes);
        }
        Write(address.bits, data.data(), count * bytes);
    }

    void Zero(Value address, unsigned bytes) {
        const std::array<std::byte, SEM_DC_ZVA_BYTES> zeros{};
        Write(address.bits, zeros.data(), bytes);
    }

    BiwaNsoResult ExecuteOrdered(OrderedMemoryForm form, std::uint32_t word) {
        if (form == OrderedMemoryForm::kClearExclusive) {
            biwa_nso_clear_exclusive(cpu, &context);
            return BIWA_NSO_OK;
        }
        const bool pair = form == OrderedMemoryForm::kLoadExclusivePair ||
                          form == OrderedMemoryForm::kStoreExclusivePair;
        const bool store = form == OrderedMemoryForm::kStoreRelease || form == OrderedMemoryForm::kStoreExclusive ||
                           form == OrderedMemoryForm::kStoreExclusivePair;
        const bool exclusive = form != OrderedMemoryForm::kLoadAcquire && form != OrderedMemoryForm::kStoreRelease;
        return AccessOrdered(store, exclusive, pair, (word >> 5) & 31, word & 31, (word >> 10) & 31,
                             (word >> 16) & 31, 1u << (word >> 30));
    }

    BiwaNsoResult AccessOrdered(bool store, bool exclusive, bool pair, unsigned rn, unsigned rt,
                                 unsigned rt2, unsigned rs, unsigned bytes) {
        const OrderedAccess access{ReadXsp(rn).bits, rt, rt2, rs, bytes, pair, exclusive};
        // Ordered forms require natural alignment. That also prevents their byte spans from wrapping.
        if (!sem_is_aligned(access.address, access.Size())) {
            if (access.exclusive) {
                biwa_nso_clear_exclusive(cpu, &context);
            }
            Fault(access.address);
            return result;
        }

        return store ? StoreOrdered(access) : LoadOrdered(access);
    }

    BiwaNsoResult LoadOrdered(const OrderedAccess& access) {
        std::array<std::byte, 16> data{};
        if (access.exclusive) {
            if (!context.read_exclusive) {
                return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
            }
            if (!context.read_exclusive(context.state, access.address, data.data(), access.Size())) {
                biwa_nso_clear_exclusive(cpu, &context);
                Fault(access.address);
                return result;
            }
        } else if (context.read_ordered) {
            if (!context.read_ordered(context.state, access.address, data.data(), access.Size())) {
                Fault(access.address);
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
            if (context.write_ordered) {
                if (!context.write_ordered(context.state, access.address, &low, access.bytes)) {
                    Fault(access.address);
                }
            } else {
                Write(access.address, &low, access.bytes);
            }
            return result;
        }
        if (!context.write_exclusive) {
            return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
        }
        if (!sem_monitor_take(cpu, access.address, access.Size())) {
            biwa_nso_clear_exclusive(cpu, &context);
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

    void WriteV(unsigned reg, Vector value) const {
        if (result == BIWA_NSO_OK) {
            RegisterBackend::WriteV(reg, value);
        }
    }

    void Read(std::uint64_t address, void* data, std::size_t size) {
        if (!biwa_checked_read(&context, address, data, size)) {
            Fault(address);
        }
    }

    void Write(std::uint64_t address, const void* data, std::size_t size) {
        if (!biwa_checked_write(&context, address, data, size)) {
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

extern "C" BiwaNsoResult biwa_nso_ordered_access(BiwaCpu* cpu, BiwaNsoContext* ctx, bool store,
                                                 bool exclusive, bool pair, unsigned rn, unsigned rt,
                                                 unsigned rt2, unsigned rs, unsigned bytes) {
    if (rn > 31 || rt > 31 || rt2 > 31 || rs > 31 ||
        (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8)) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    CheckedMemoryBackend backend{{cpu}, *ctx};
    return backend.AccessOrdered(store, exclusive, pair, rn, rt, rt2, rs, bytes);
}

extern "C" BiwaNsoResult biwa_nso_load_store(BiwaCpu* cpu, BiwaNsoContext* context, std::uint32_t word) {
    const auto op = biwa::a64::Decode(word);
    if (!op) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    return biwa::runtime::CheckedLoadStore(cpu, context, word, *op);
}

BiwaNsoResult biwa::runtime::CheckedLoadStore(BiwaCpu* cpu, BiwaNsoContext* context, std::uint32_t word, a64::Op op) {
    CheckedMemoryBackend backend{{cpu}, *context};
    const auto ordered = biwa::a64::ClassifyOrderedMemory(op);
    if (ordered != OrderedMemoryForm::kOther) {
        return backend.ExecuteOrdered(ordered, word);
    }
    if (biwa::a64::LowerMemory(backend, op, word, cpu->pc) != biwa::a64::Lowered::kDone) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    return backend.result;
}
