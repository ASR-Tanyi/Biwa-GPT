// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>

#include "biwa/a64/cpu.h"

namespace biwa::a64 {

enum class StepResult : std::uint8_t {
    kOk,              // executed; pc is the next instruction or the branch target
    kUndefined,       // not an instruction at EL0 (unallocated, reserved or privileged): pc unchanged
    kNotImplemented,  // an instruction the interpreter cannot run yet: pc unchanged
    kSupervisorCall,  // SVC: pc is the next instruction; the SVC number is in the word
    kBreakpoint,      // BRK: pc unchanged
    kAlignmentFault,  // an exclusive or ordered access to an unaligned address: pc unchanged
};

// Executes `word`, the instruction at cpu.pc, through the shared semantics (biwa/a64/a64_sem.h)
// and moves pc on. Reserved field values are rejected here, before any semantics run, the same
// check the lifter makes (docs/design/04-cpu-recompiler.md). Instructions run as at EL0 under
// Horizon: cache maintenance, DC ZVA, CTR_EL0 and the wait hints are allowed there.
StepResult Step(BiwaCpu& cpu, std::uint32_t word);

// Why Run stopped.
enum class StopReason : std::uint8_t {
    kStep,         // an instruction did not complete with kOk: RunResult::step says how
    kStopAddress,  // pc reached RunOptions::stop_address; the instruction there has not run
    kStepLimit,    // RunOptions::max_steps instructions ran
    kPcAlignment,  // pc is not a multiple of 4 (a PC alignment fault); nothing ran there
};

struct RunOptions {
    std::uint64_t stop_address = ~std::uint64_t{0};  // the default is never reached (not aligned)
    std::uint64_t max_steps = ~std::uint64_t{0};
};

struct RunResult {
    StopReason reason = StopReason::kStep;
    StepResult step = StepResult::kOk;  // for kStep
    std::uint64_t steps = 0;            // instructions that completed; an SVC counts
};

// Runs guest code from cpu.pc: fetches each instruction from guest memory (guest addresses are
// host addresses) and steps it, until one of the stops above. The guest's FP environment is set
// from FPCR on entry; on exit the raised flags are folded into FPSR and the host's environment is
// restored (docs/design/04-cpu-recompiler.md, "Floating point and SIMD").
RunResult Run(BiwaCpu& cpu, const RunOptions& options = {});

}  // namespace biwa::a64
