// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <span>

#include "biwa/a64/fp.h"
#include "biwa/a64/interpreter.h"
#include "biwa/nx/nso.h"
#include "biwa/runtime/module.h"

#ifdef _WIN32
#include <windows.h>
#endif

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

constexpr std::uint64_t kReturnPc = 0x100000;
constexpr std::uint64_t kLimit = 32;

struct HostException {
    unsigned depth;
    unsigned mxcsr;
};

bool TestHostUnwind() {
#ifdef _WIN32
    for (const std::uint64_t offset : {0x40, 0x80}) {
        const auto blocks = std::span(biwa_nso_program.blocks, biwa_nso_program.block_count);
        const auto block = std::ranges::find(blocks, offset, &BiwaNsoBlock::offset);
        DWORD64 image_base = 0;
        if (block == blocks.end() || !RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(block->native),
                                                            &image_base, nullptr)) {
            std::cerr << "The generated caller and callee must have Windows unwind entries\n";
            return false;
        }
    }
#endif
    BiwaThread previous{};
    std::uint64_t budget = 77;
    BiwaCpu cpu{};
    cpu.thread = &previous;
    cpu.x[2] = 1;
    cpu.fpcr = SEM_FPCR_FZ | (1u << SEM_FPCR_RMODE_SHIFT);
    BiwaNsoContext context{.block_budget = &budget};
    const auto host = biwa_fp_save();
    const unsigned caller = SEM_MXCSR_MASKS | 0x2000u | 0x20u;
    _mm_setcsr(caller);
    bool restored = false;
    try {
        biwa_nso_execute(&biwa_nso_program, &cpu, &context, kReturnPc, kLimit);
    } catch (const HostException& exception) {
        restored = exception.depth == 1 && exception.mxcsr == caller && _mm_getcsr() == caller &&
                   cpu.x[30] == 0x48 && cpu.pc == 0x80 && cpu.thread == &previous &&
                   context.block_budget == &budget && budget == 77 && cpu.fpsr == 0;
    }
    biwa_fp_restore(&host);
    if (!restored) {
        std::cerr << "A host exception must restore the run binding and the caller's MXCSR\n";
    }
    return restored;
}

bool RunReference(const biwa::nx::Nso& nso, BiwaCpu& cpu) {
    cpu.x[30] = kReturnPc;
    const auto text_size = nso.segment(biwa::nx::NsoSegmentKind::kText).size;
    for (std::uint64_t steps = 0; steps < kLimit && cpu.pc != kReturnPc; ++steps) {
        if (cpu.pc % 4 != 0 || !biwa::nx::RangeFits(cpu.pc, 4, text_size)) {
            return false;
        }
        if (cpu.pc == 0xa0) {
            cpu.x[0] = 7;
            cpu.pc = cpu.x[30];
            continue;
        }
        if (cpu.pc == 0x80) {
            cpu.x[0] += 4;
        }
        std::uint32_t word = 0;
        std::memcpy(&word, nso.image.data() + cpu.pc, sizeof(word));
        if (biwa::a64::Step(cpu, word) != biwa::a64::StepResult::kOk) {
            return false;
        }
    }
    return cpu.pc == kReturnPc;
}

bool Agrees(const biwa::nx::Nso& nso, std::uint64_t x0, std::uint64_t target) {
    BiwaCpu compiled{};
    compiled.x[0] = x0;
    compiled.x[1] = target;
    compiled.sp = 0x8000;
    compiled.nzcv = 0xf0000000;
    BiwaCpu interpreted = compiled;
    if (!RunReference(nso, interpreted)) {
        std::cerr << "The reference interpreter failed at PC " << interpreted.pc << '\n';
        return false;
    }
    const auto result = biwa_nso_run(&biwa_nso_program, &compiled, kReturnPc, kLimit);
    if (result != BIWA_NSO_OK || compiled.pc != interpreted.pc || compiled.nzcv != interpreted.nzcv ||
        compiled.sp != interpreted.sp || !std::ranges::equal(compiled.x, interpreted.x)) {
        std::cerr << "Compiled state differs for x0 " << x0 << " and indirect target " << target << '\n';
        return false;
    }
    return true;
}

}  // namespace

extern "C" void biwa_port_add_bonus(BiwaCpu* cpu) {
    if (cpu->x[2] == 1) {
        const unsigned mxcsr = _mm_getcsr();
        _mm_setcsr(SEM_MXCSR_MASKS | 0x08u);
        throw HostException{cpu->thread->native_depth, mxcsr};
    }
    cpu->x[0] += 4;
}

extern "C" void biwa_port_replace_function(BiwaCpu* cpu) {
    cpu->x[0] = 7;
}

int main(int argc, char** argv) {
    if (argc != 2 || !TestHostUnwind()) {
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

    constexpr std::array<std::uint64_t, 4> values{0, 20, UINT64_MAX - 4, UINT64_MAX - 7};
    constexpr std::array<std::uint64_t, 3> targets{0, 0x90, 0xa0};
    for (const auto target : targets) {
        for (const auto x0 : values) {
            if (!Agrees(*nso, x0, target)) {
                return 1;
            }
        }
    }
    for (const auto target : {UINT64_C(0x91), UINT64_C(0x98), UINT64_C(0xf000)}) {
        BiwaCpu cpu{};
        cpu.x[1] = target;
        if (biwa_nso_run(&biwa_nso_program, &cpu, kReturnPc, kLimit) != BIWA_NSO_MISSING_BLOCK ||
            cpu.pc != target || cpu.x[30] != 0x54) {
            std::cerr << "A missing indirect target should report its PC and preserve the guest link\n";
            return 1;
        }
    }
    BiwaCpu cpu{};
    if (biwa_nso_run(&biwa_nso_program, &cpu, kReturnPc, 1) != BIWA_NSO_BLOCK_LIMIT || cpu.pc != 0x40) {
        std::cerr << "The transfer limit should stop at the next block\n";
        return 1;
    }
    if (biwa_nso_run(&biwa_nso_program, &cpu, 4, 1) != BIWA_NSO_INVALID_PROGRAM || cpu.pc != 0x40) {
        std::cerr << "An in-module host return address should be rejected before entry\n";
        return 1;
    }
    return 0;
}
