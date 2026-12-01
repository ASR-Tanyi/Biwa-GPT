/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef BIWA_RUNTIME_MODULE_H
#define BIWA_RUNTIME_MODULE_H

#include <stddef.h>
#include <stdint.h>

#include "biwa/a64/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BiwaNsoBlock {
    uint64_t offset;
    void (*run)(BiwaCpu* cpu);
} BiwaNsoBlock;

typedef struct BiwaNsoProgram {
    uint64_t entry;
    uint64_t text_size;
    const BiwaNsoBlock* blocks; /* Generated table, sorted by offset. */
    size_t block_count;
} BiwaNsoProgram;

typedef enum BiwaNsoResult {
    BIWA_NSO_OK,
    BIWA_NSO_INVALID_PROGRAM,
    BIWA_NSO_MISSING_BLOCK,
    BIWA_NSO_BLOCK_LIMIT
} BiwaNsoResult;

/* Module-relative PCs. return_pc is an aligned address outside the module's text.
   On failure after entry, cpu->pc identifies the current guest transfer target. */
BiwaNsoResult biwa_nso_run(const BiwaNsoProgram* program, BiwaCpu* cpu, uint64_t return_pc, uint64_t max_blocks);

#ifdef __cplusplus
}
#endif

#endif
