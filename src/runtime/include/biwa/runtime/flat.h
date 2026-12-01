/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef BIWA_RUNTIME_FLAT_H
#define BIWA_RUNTIME_FLAT_H

#include <stddef.h>
#include <stdint.h>

#include "biwa/a64/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { BIWA_FLAT_PORT_ABI = 1 };

typedef void (*BiwaFlatHook)(BiwaCpu* cpu);

typedef struct BiwaFlatHookBinding {
    uint64_t offset;
    BiwaFlatHook callback;
} BiwaFlatHookBinding;

typedef struct BiwaFlatPort {
    uint32_t abi_version;
    uint64_t image_id;
    /* Strictly increasing instruction offsets. The runtime validates before entry. */
    const BiwaFlatHookBinding* hooks;
    size_t hook_count;
    /* If present, this replaces the entire guest entry, including its hooks. */
    BiwaFlatHook takeover;
} BiwaFlatPort;

typedef struct BiwaFlatProgram {
    uint64_t image_id;
    uint64_t text_size;
    void (*entry)(BiwaCpu* cpu, const BiwaFlatPort* port);
} BiwaFlatProgram;

typedef enum BiwaFlatResult {
    BIWA_FLAT_OK,
    BIWA_FLAT_INVALID_PROGRAM,
    BIWA_FLAT_INVALID_PORT,
    BIWA_FLAT_IMAGE_MISMATCH,
    BIWA_FLAT_UNEXPECTED_RETURN
} BiwaFlatResult;

/* Enters the single guest function at PC 0 with X30 set to return_pc.
   The exit PC is the RET target. Validation failures leave cpu untouched. */
BiwaFlatResult biwa_flat_run(const BiwaFlatProgram* program, const BiwaFlatPort* port,
                             BiwaCpu* cpu, uint64_t return_pc);

/* Called by emitted code after biwa_flat_run validates its bindings. The callback
   sees the instruction's PC and may edit registers. Control returns to this instruction. */
void biwa_flat_before_instruction(BiwaCpu* cpu, const BiwaFlatPort* port, uint64_t offset);

#ifdef __cplusplus
}
#endif

#endif
