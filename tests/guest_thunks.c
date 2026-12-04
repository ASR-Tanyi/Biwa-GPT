/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <stdio.h>

#include "biwa/a64/fp.h"
#include "biwa/runtime/module.h"

static const uint64_t kReturn = UINT64_C(0x10000);
static const uint64_t kSlots = UINT64_C(0x8000);

static BiwaNsoResult call_target(BiwaCpu* cpu, BiwaNsoContext* context) {
    cpu->x[30] = context->base + 4;
    cpu->pc = cpu->x[0];
    return BIWA_NSO_OK;
}

static BiwaNsoResult finish(BiwaCpu* cpu, BiwaNsoContext* context) {
    (void)context;
    cpu->pc = kReturn;
    return BIWA_NSO_OK;
}

static BiwaNsoResult double_argument(BiwaCpu* cpu, BiwaNsoContext* context) {
    (void)context;
    cpu->x[1] *= 2;
    return BIWA_NSO_OK;
}

static BiwaNsoResult fail_access(BiwaCpu* cpu, BiwaNsoContext* context) {
    context->fault_address = cpu->x[1];
    return BIWA_NSO_MEMORY_FAULT;
}

static BiwaNsoResult supervisor_call(BiwaCpu* cpu, BiwaNsoContext* context, uint16_t number) {
    if (number != 0x24) {
        return BIWA_NSO_SUPERVISOR_CALL;
    }
    if (context->svc != number || cpu->pc != 0x4004 || cpu->excl.valid) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    cpu->x[1] = 42;
    return BIWA_NSO_OK;
}

static const unsigned kCallerMxcsr = SEM_MXCSR_MASKS | 0x2000u | 0x20u;
static const unsigned kGuestFlush = SEM_MXCSR_MASKS | 0x8040u;

static BiwaNsoResult fp_nested_entry(BiwaCpu* cpu, BiwaNsoContext* context) {
    return _mm_getcsr() == kGuestFlush ? finish(cpu, context) : BIWA_NSO_HOST_CALLBACK_FAILED;
}

static BiwaNsoResult fp_thunk(BiwaCpu* cpu, BiwaNsoContext* context) {
    (void)context;
    if (_mm_getcsr() != kCallerMxcsr || cpu->fpsr != (SEM_FPSR_QC | SEM_FPSR_DZC)) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    static const BiwaNsoBlock block = {.run = fp_nested_entry};
    static const BiwaNsoProgram program = {.text_size = 4, .blocks = &block, .block_count = 1};
    BiwaCpu nested = {.fpcr = SEM_FPCR_FZ};
    BiwaNsoContext inner = {.base = 0x6000};
    _mm_setcsr(SEM_MXCSR_MASKS | 0x08u);
    if (biwa_nso_execute(&program, &nested, &inner, kReturn, 1) != BIWA_NSO_OK ||
        _mm_getcsr() != (SEM_MXCSR_MASKS | 0x08u) || nested.fpsr != 0) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    cpu->fpcr = SEM_FPCR_FZ;
    return BIWA_NSO_OK;
}

static BiwaNsoResult fp_svc(BiwaCpu* cpu, BiwaNsoContext* context, uint16_t number) {
    (void)context;
    if (number != 0x24 || _mm_getcsr() != kCallerMxcsr || cpu->fpsr != (SEM_FPSR_QC | SEM_FPSR_DZC)) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    cpu->fpcr = 0;
    _mm_setcsr(SEM_MXCSR_MASKS | 0x01u);
    return BIWA_NSO_OK;
}

static BiwaNsoResult fp_start(BiwaCpu* cpu, BiwaNsoContext* context) {
    if (_mm_getcsr() != kGuestFlush) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    _mm_setcsr(kGuestFlush | 0x04u);
    if (biwa_nso_svc(cpu, context, 0x24) != BIWA_NSO_OK || _mm_getcsr() != SEM_MXCSR_MASKS) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    return call_target(cpu, context);
}

static BiwaNsoResult fp_finish(BiwaCpu* cpu, BiwaNsoContext* context) {
    return _mm_getcsr() == kGuestFlush ? finish(cpu, context) : BIWA_NSO_HOST_CALLBACK_FAILED;
}

static bool check_mxcsr(void) {
    static const BiwaNsoBlock blocks[] = {{0, fp_start}, {4, fp_finish}};
    static const BiwaNsoProgram program = {.text_size = 8, .blocks = blocks, .block_count = 2};
    const BiwaGuestThunk slots[] = {fp_thunk};
    BiwaNsoContext context = {
        .base = 0x4000, .thunk_base = kSlots, .thunks = slots, .thunk_count = 1, .supervisor_call = fp_svc,
    };
    BiwaCpu cpu = {.x = {kSlots}, .fpcr = SEM_FPCR_FZ, .fpsr = SEM_FPSR_QC};
    const BiwaFpEnvironment host = biwa_fp_save();
    _mm_setcsr(kCallerMxcsr);
    const bool ok = biwa_nso_execute(&program, &cpu, &context, kReturn, 3) == BIWA_NSO_OK &&
                    _mm_getcsr() == kCallerMxcsr && cpu.fpsr == (SEM_FPSR_QC | SEM_FPSR_DZC);
    biwa_fp_restore(&host);
    return ok;
}

int main(void) {
    static const BiwaNsoBlock blocks[] = {{0, call_target}, {4, finish}};
    static const BiwaNsoProgram program = {.entry = 0, .text_size = 8, .blocks = blocks, .block_count = 2};
    const BiwaGuestThunk slots[] = {double_argument, NULL, fail_access};
    BiwaNsoContext context = {
        .base = 0x4000, .thunk_base = kSlots, .thunks = slots, .thunk_count = sizeof(slots) / sizeof(slots[0]),
    };
    BiwaCpu cpu = {.x = {kSlots, 21}};
    if (biwa_nso_execute(&program, &cpu, &context, kReturn, 3) != BIWA_NSO_OK || cpu.x[1] != 42 ||
        cpu.pc != kReturn || cpu.x[30] != context.base + 4) {
        fputs("A guest thunk should run once and resume at the guest link register\n", stderr);
        return 1;
    }
    const uint64_t rejected[] = {kSlots + 1, kSlots + 4, kSlots + 12};
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i) {
        cpu.x[0] = rejected[i];
        if (biwa_nso_execute(&program, &cpu, &context, kReturn, 3) != BIWA_NSO_MISSING_BLOCK ||
            cpu.pc != rejected[i] || cpu.x[1] != 42) {
            fputs("Unaligned, empty and out-of-range slots should never dispatch\n", stderr);
            return 1;
        }
    }
    cpu.x[0] = kSlots + 8;
    if (biwa_nso_execute(&program, &cpu, &context, kReturn, 3) != BIWA_NSO_MEMORY_FAULT ||
        cpu.pc != kSlots + 8 || context.fault_address != 42) {
        fputs("A thunk fault should preserve the guest entry PC and report the fault address\n", stderr);
        return 1;
    }

    const uint64_t invalid_bases[] = {0, kSlots + 1, context.base - 4, kReturn - 4, UINT64_MAX - 3};
    for (size_t i = 0; i < sizeof(invalid_bases) / sizeof(invalid_bases[0]); ++i) {
        context.thunk_base = invalid_bases[i];
        if (biwa_nso_execute(&program, &cpu, &context, kReturn, 3) != BIWA_NSO_INVALID_PROGRAM ||
            cpu.pc != kSlots + 8) {
            fputs("Invalid thunk ranges should be rejected before guest state changes\n", stderr);
            return 1;
        }
    }
    BiwaCpu svc_cpu = {.pc = 0x4000, .excl = {.valid = 1}};
    BiwaNsoContext svc_context = {.supervisor_call = supervisor_call};
    if (biwa_nso_svc(&svc_cpu, &svc_context, 0x24) != BIWA_NSO_OK ||
        svc_cpu.x[1] != 42 || svc_context.svc != 0 ||
        biwa_nso_svc(&svc_cpu, &svc_context, 0x1234) != BIWA_NSO_SUPERVISOR_CALL ||
        svc_context.svc != 0x1234 || svc_cpu.pc != 0x4008) {
        fputs("Handled and unhandled SVCs should report the expected resume PC and SVC state\n", stderr);
        return 1;
    }
    if (!check_mxcsr()) {
        fputs("SVCs, thunks and nested guest entry must isolate FP state\n", stderr);
        return 1;
    }
    return 0;
}
