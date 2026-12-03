// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <iostream>
#include <random>

#include "biwa/a64/interpreter.h"
#include "biwa/nx/nso.h"
#include "biwa/runtime/module.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

constexpr std::size_t kArenaSize = 0x10000;
constexpr std::uint32_t kReturn = 0xd65f0360;  // RET X27
constexpr std::array kFaultOffsets{kArenaSize - 16, kArenaSize - 32, kArenaSize - 32, kArenaSize - 64};

struct Arena {
    alignas(4096) std::array<std::uint8_t, kArenaSize> bytes;
    std::size_t limit = kArenaSize;
    unsigned accesses = 0;

    [[nodiscard]] std::uint64_t Base() const { return reinterpret_cast<std::uintptr_t>(bytes.data()); }

    std::uint8_t* Access(std::uint64_t address, std::size_t size) {
        ++accesses;
        if (address < Base() || address - Base() > limit || size > limit - (address - Base())) {
            return nullptr;
        }
        return bytes.data() + (address - Base());
    }

    [[nodiscard]] BiwaNsoContext Context() {
        return {
            .base = Base(),
            .state = this,
            .read = [](void* state, std::uint64_t address, void* out, std::size_t size) {
                if (const auto* src = static_cast<Arena*>(state)->Access(address, size)) {
                    std::memcpy(out, src, size);
                    return true;
                }
                return false;
            },
            .write = [](void* state, std::uint64_t address, const void* data, std::size_t size) {
                if (auto* dst = static_cast<Arena*>(state)->Access(address, size)) {
                    std::memcpy(dst, data, size);
                    return true;
                }
                return false;
            },
        };
    }
};

BiwaCpu RandomCpu(std::mt19937_64& rng, std::uint64_t base, std::uint64_t entry) {
    BiwaCpu cpu{};
    for (auto& reg : cpu.x) {
        reg = rng();
    }
    for (auto& reg : cpu.v) {
        for (auto& byte : reg) {
            byte = static_cast<std::uint8_t>(rng());
        }
    }
    cpu.nzcv = static_cast<std::uint32_t>(rng()) & 0xf0000000;
    cpu.x[0] = base + 0x7801;
    cpu.x[1] = base + 0x780b;
    cpu.x[3] = base + 0x7817;
    cpu.x[5] = rng() % 13 - 6;                    // Full-width register offset.
    cpu.x[6] = (rng() << 32) | (rng() % 7);       // UXTW drops high bits.
    cpu.x[7] = (rng() << 32) | 0xfffffffc;        // SXTW sign-extends the low word.
    cpu.sp = base + 0x7900;
    cpu.pc = base + entry;
    cpu.x[27] = base + kArenaSize;
    cpu.x[30] = cpu.x[27];
    return cpu;
}

bool SameCpu(const BiwaCpu& a, const BiwaCpu& b) {
    return a.pc == b.pc && a.sp == b.sp && a.nzcv == b.nzcv && std::ranges::equal(a.x, b.x) &&
           std::memcmp(a.v, b.v, sizeof(a.v)) == 0;
}

bool Compare(Arena& arena, BiwaNsoProgram& program, BiwaCpu before, std::uint32_t word) {
    const auto initial = arena.bytes;
    auto context = arena.Context();
    arena.accesses = 0;
    auto compiled = before;
    const bool memory = biwa_nso_is_load_store(word);
    if (biwa_nso_execute(&program, &compiled, &context, before.x[27], 2) != BIWA_NSO_OK ||
        arena.accesses != static_cast<unsigned>(memory)) {
        return false;
    }
    const auto output = arena.bytes;
    arena.bytes = initial;

    auto reference = before;
    using biwa::a64::StepResult;
    if (biwa::a64::Step(reference, word) != StepResult::kOk ||
        biwa::a64::Step(reference, kReturn) != StepResult::kOk ||
        !SameCpu(compiled, reference) || arena.bytes != output) {
        return false;
    }
    if (memory) {
        arena.bytes = initial;
        arena.accesses = 0;
        auto checked = before;
        if (biwa_nso_load_store(&checked, &context, word) != BIWA_NSO_OK || arena.accesses != 1) {
            return false;
        }
        checked.pc = reference.pc;
        return SameCpu(checked, reference) && arena.bytes == output;
    }
    return true;
}

bool Faults(Arena& arena, BiwaNsoProgram& program, BiwaCpu before, std::uint32_t word, std::size_t offset) {
    before.sp = arena.Base() + kArenaSize - 32;
    before.x[0] = before.sp + 3;
    arena.limit = kArenaSize - 16;
    const auto initial = arena.bytes;
    auto context = arena.Context();
    auto compiled = before;
    arena.accesses = 0;
    const auto result = biwa_nso_execute(&program, &compiled, &context, before.x[27], 2);
    if (result != BIWA_NSO_MEMORY_FAULT || context.fault_address != arena.Base() + offset ||
        arena.accesses != 1 || !SameCpu(compiled, before) || arena.bytes != initial) {
        return false;
    }
    auto checked = before;
    arena.accesses = 0;
    context.fault_address = 0;
    return biwa_nso_load_store(&checked, &context, word) == BIWA_NSO_MEMORY_FAULT &&
           context.fault_address == arena.Base() + offset && arena.accesses == 1 &&
           SameCpu(checked, before) && arena.bytes == initial;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        return 1;
    }
    const auto file = biwa::nx::OpenFileStorage(std::filesystem::path(argv[1]));
    if (!file) {
        std::cerr << file.error() << '\n';
        return 1;
    }
    const auto nso = biwa::nx::ReadNso(**file);
    if (!nso) {
        std::cerr << nso.error() << '\n';
        return 1;
    }
    auto program = biwa_nso_program;
    const auto end = program.text_size;
    const auto fault_begin = end - 8 * kFaultOffsets.size();
    std::mt19937_64 rng(0xb17a);
    Arena arena;
    for (auto& byte : arena.bytes) {
        byte = static_cast<std::uint8_t>(rng());
    }
    for (std::uint64_t pc = 0x40; pc < end; pc += 8) {
        program.entry = pc;
        std::uint32_t word;
        std::memcpy(&word, nso->image.data() + pc, sizeof(word));
        for (unsigned sample = 0; sample < 4; ++sample) {
            const auto cpu = RandomCpu(rng, arena.Base(), pc);
            const bool pass = pc < fault_begin ? Compare(arena, program, cpu, word)
                                              : Faults(arena, program, cpu, word, kFaultOffsets[(pc - fault_begin) / 8]);
            if (!pass) {
                std::cerr << std::format("SIMD comparison failed for {:#010x} at {:#x}, sample {}\n", word, pc, sample);
                return 1;
            }
        }
    }
    return 0;
}
