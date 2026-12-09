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
#include "biwa/a64/fp.h"
#include "biwa/nx/nso.h"
#include "biwa/runtime/module.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

constexpr std::size_t kArenaSize = 0x10000;
constexpr std::uint32_t kReturn = 0xd65f0360;  // RET X27
constexpr std::size_t kFpModeProbeSize = 13 * sizeof(std::uint32_t);
constexpr std::array kFaultOffsets{
    kArenaSize - 16, kArenaSize - 32, kArenaSize - 32, kArenaSize - 64, kArenaSize - 5, kArenaSize - 29,
};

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

BiwaCpu RandomCpu(std::mt19937_64& rng, std::uint64_t base, std::uint64_t entry, unsigned sample) {
    BiwaCpu cpu{};
    for (auto& reg : cpu.x) {
        reg = rng();
    }
    cpu.fpcr = ((sample & 3) << SEM_FPCR_RMODE_SHIFT) | ((sample & 4) ? SEM_FPCR_FZ : 0) |
               ((rng() & 1) ? SEM_FPCR_DN : 0) | ((rng() & 1) ? SEM_FPCR_AHP : 0);
    cpu.fpsr = (sample & 1) ? SEM_FPSR_QC : 0;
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
    cpu.x[8] = base + 0x7821;
    cpu.sp = base + 0x7900;
    cpu.pc = base + entry;
    cpu.x[27] = base + kArenaSize;
    cpu.x[30] = cpu.x[27];
    return cpu;
}

bool IsVectorRound(std::uint32_t word) {
    return (word & 0x9f3fec00u) == 0x0e218800u;
}

void EdgeInputs(BiwaCpu& cpu, std::uint32_t word, unsigned sample) {
    const unsigned n = (word >> 5) & 31;
    const unsigned m = (word >> 16) & 31;
    constexpr std::array reductions{0x0e31b800u, 0x0e30a800u, 0x2e30a800u, 0x0e31a800u, 0x2e31a800u};
    if (std::ranges::find(reductions, word & 0xbf3ffc00u) != reductions.end()) {
        // Signed extremes in the active half and values that would contaminate a D-form reduction.
        const auto low = (sample & 1) ? UINT64_C(0xfefdfcfbfaf9f8f7) : UINT64_C(0x7e7d7c7b7a797877);
        const auto high = (sample & 4) ? UINT64_C(0xffffffffffffffff) : 0;
        sem_write_v(&cpu, n, sem_vector_halves(low, high));
        return;
    }
    const bool dbl = (word & (1u << 22)) != 0;
    if (IsVectorRound(word) && (sample & 1)) {
        // Positive and negative halfway values test tie rounding, negative zero, and FRINTX's IXC.
        const std::array single{0x3fc00000u, 0xbf000000u, 0x40200000u, 0xc0200000u};
        const std::array doubles{UINT64_C(0x3ff8000000000000), UINT64_C(0xbfe0000000000000)};
        std::memcpy(cpu.v[n], dbl ? static_cast<const void*>(doubles.data()) : single.data(), 16);
        return;
    }
    // Active subnormals, signed-zero ties, and minimum-normal narrowing. Inactive lanes include NaNs.
    const std::array single_a{0x00000100u, 0x80000000u, 0x7f800001u, 0u};
    const std::array single_b{0x7e967699u, 0x00000000u, 0x7fc00400u, 0u};
    const std::array double_a{UINT64_C(0x380fffffffffffff), UINT64_C(0x8000000000000000)};
    const std::array double_b{UINT64_C(0x0000000000000001), UINT64_C(0x7ff0000000000001)};
    if ((word & 0xff200c00u) == 0x1e200400u) {
        // For FCCMP/FCCMPE EQ and NE, exercise both branches with a signaling NaN.
        cpu.nzcv = (sample & 1) ? (1u << 30) : 0;
        const auto signaling_nan = dbl ? UINT64_C(0x7ff0000000000001) : UINT64_C(0x7f800001);
        sem_write_v(&cpu, n, sem_vector_halves(signaling_nan, 0));
        return;
    }
    const bool reverse = (sample & 1) != 0;
    const auto* a = dbl ? static_cast<const void*>((reverse ? double_b : double_a).data())
                        : static_cast<const void*>((reverse ? single_b : single_a).data());
    const auto* b = dbl ? static_cast<const void*>((reverse ? double_a : double_b).data())
                        : static_cast<const void*>((reverse ? single_a : single_b).data());
    std::memcpy(cpu.v[n], a, 16);
    if (n != m) {
        std::memcpy(cpu.v[m], b, 16);
    }
}

bool SameCpu(const BiwaCpu& a, const BiwaCpu& b) {
    return a.pc == b.pc && a.sp == b.sp && a.nzcv == b.nzcv && std::ranges::equal(a.x, b.x) &&
           a.fpcr == b.fpcr && (a.fpsr & ~0x9Fu) == (b.fpsr & ~0x9Fu) && std::memcmp(a.v, b.v, sizeof(a.v)) == 0;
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
    const auto host_fp = biwa_fp_save();
    sem_fp_enter(&reference);
    const bool ran = biwa::a64::Step(reference, word) == StepResult::kOk &&
                     biwa::a64::Step(reference, kReturn) == StepResult::kOk;
    sem_fp_fold(&reference);
    biwa_fp_restore(&host_fp);
    const bool scalar_integer_conversion = (word & UINT32_C(0x7f20fc00)) == UINT32_C(0x1e200000);
    const bool scalar_simd_conversion = (word & 0xdfbffc00u) == 0x5ea1b800u;
    const bool conditional_fp_compare = (word & 0xff200c00u) == 0x1e200400u;
    if (!ran || !SameCpu(compiled, reference) || arena.bytes != output ||
        ((scalar_integer_conversion || scalar_simd_conversion || conditional_fp_compare || IsVectorRound(word)) &&
         compiled.fpsr != reference.fpsr)) {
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

bool CheckFpModeWrites(Arena& arena, BiwaNsoProgram& program, const biwa::nx::Nso& nso, std::mt19937_64& rng) {
    program.entry = program.text_size - kFpModeProbeSize;
    for (unsigned flush = 0; flush < 2; ++flush) {
        auto before = RandomCpu(rng, arena.Base(), program.entry, (1 - flush) * 4);
        before.x[10] = flush ? SEM_FPCR_FZ : 0;
        before.x[11] = SEM_FPSR_QC;
        before.x[15] = (flush ? 0 : SEM_FPCR_FZ) | (1u << SEM_FPCR_RMODE_SHIFT);
        sem_write_v(&before, 1, sem_vector_halves(0x4180000041000000, 0));  // 8, 16, 0, 0
        sem_write_v(&before, 2, sem_vector_halves(0x4000000040000000, 0));  // 2, 2, 0, 0
        sem_write_v(&before, 4, sem_vector_halves(0x8000010000000100, 0));  // Positive and negative subnormal.
        sem_write_v(&before, 5, sem_vector_halves(0x7e9676997e967699, 0));
        sem_write_v(&before, 7, sem_vector_halves(0x380fffffffffffff, 0));  // Just below single min normal.
        sem_write_v(&before, 18, sem_vector_halves(0x3f800000, 0));  // 1.0
        sem_write_v(&before, 19, sem_vector_halves(0x33800000, 0));  // Half an ULP at 1.0.
        auto compiled = before;
        auto context = arena.Context();
        const auto result = biwa_nso_execute(&program, &compiled, &context, before.x[27], 2);
        if (result != BIWA_NSO_OK || compiled.x[12] != SEM_FPSR_QC ||
            sem_v_get(&compiled, 16, 4) != 0x3f800000 || sem_v_get(&compiled, 17, 4) != 0x3f800001 ||
            ((sem_v_get(&compiled, 3, 4) == 0) != (flush != 0)) ||
            ((sem_v_get(&compiled, 20, 4) == 0) != (flush == 0))) {
            std::cerr << std::format("FP mode probe FZ={} result={} PC={:#x}, FDIV FPSR={:#x}\n", flush,
                                     static_cast<int>(result), compiled.pc, compiled.x[12]);
            return false;
        }
        auto reference = before;
        const auto host_fp = biwa_fp_save();
        sem_fp_enter(&reference);
        bool ran = true;
        for (auto pc = program.entry; pc < program.text_size && ran; pc += 4) {
            std::uint32_t word;
            std::memcpy(&word, nso.image.data() + pc, sizeof(word));
            ran = biwa::a64::Step(reference, word) == biwa::a64::StepResult::kOk;
        }
        sem_fp_fold(&reference);
        biwa_fp_restore(&host_fp);
        if (!ran || !SameCpu(compiled, reference) || compiled.fpsr != reference.fpsr) {
            std::cerr << std::format("FP mode probe FZ={} FMUL FPSR={:#x}/{:#x}, FCVT FPSR={:#x}/{:#x}, "
                                     "FCVT result={:#x}/{:#x}\n", flush, compiled.x[13], reference.x[13],
                                     compiled.x[14], reference.x[14], sem_v_get(&compiled, 6, 4),
                                     sem_v_get(&reference, 6, 4));
            return false;
        }
    }
    return true;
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
    const auto end = program.text_size - kFpModeProbeSize;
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
        for (unsigned sample = 0; sample < 8; ++sample) {
            auto cpu = RandomCpu(rng, arena.Base(), pc, sample);
            if ((sample & 2) != 0) {
                EdgeInputs(cpu, word, sample);
            }
            const bool pass = pc < fault_begin ? Compare(arena, program, cpu, word)
                                              : Faults(arena, program, cpu, word, kFaultOffsets[(pc - fault_begin) / 8]);
            if (!pass) {
                std::cerr << std::format("SIMD comparison failed for {:#010x} at {:#x}, sample {}\n", word, pc, sample);
                return 1;
            }
        }
    }
    if (!CheckFpModeWrites(arena, program, *nso, rng)) {
        std::cerr << "In-block FP mode, FPSR, or active-lane handling differs from the interpreter\n";
        return 1;
    }
    return 0;
}
