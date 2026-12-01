/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/runtime/module.h"

static const BiwaNsoBlock* find_block(const BiwaNsoProgram* program, uint64_t pc) {
    size_t first = 0;
    size_t end = program->block_count;
    while (first < end) {
        const size_t mid = first + (end - first) / 2;
        if (program->blocks[mid].offset < pc) {
            first = mid + 1;
        } else {
            end = mid;
        }
    }
    return first < program->block_count && program->blocks[first].offset == pc ? &program->blocks[first] : NULL;
}

BiwaNsoResult biwa_nso_run(const BiwaNsoProgram* program, BiwaCpu* cpu, uint64_t return_pc, uint64_t max_blocks) {
    if (!program || !cpu || !program->blocks || program->block_count == 0 ||
        program->entry >= program->text_size || program->entry % 4 != 0 ||
        return_pc < program->text_size || return_pc % 4 != 0 || !find_block(program, program->entry)) {
        return BIWA_NSO_INVALID_PROGRAM;
    }

    cpu->pc = program->entry;
    cpu->x[30] = return_pc;
    while (cpu->pc != return_pc) {
        if (max_blocks == 0) {
            return BIWA_NSO_BLOCK_LIMIT;
        }
        const BiwaNsoBlock* block = find_block(program, cpu->pc);
        if (!block || !block->run) {
            return BIWA_NSO_MISSING_BLOCK;
        }
        --max_blocks;
        block->run(cpu);
    }
    return BIWA_NSO_OK;
}
