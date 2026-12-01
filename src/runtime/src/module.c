/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/runtime/module.h"

#include "biwa/a64/a64_sem.h"

static const BiwaNsoBlock* find_block(const BiwaNsoProgram* program, uint64_t offset) {
    size_t first = 0;
    size_t end = program->block_count;
    while (first < end) {
        const size_t mid = first + (end - first) / 2;
        if (program->blocks[mid].offset < offset) {
            first = mid + 1;
        } else {
            end = mid;
        }
    }
    return first < program->block_count && program->blocks[first].offset == offset ? &program->blocks[first] : NULL;
}

static bool in_range(uint64_t pc, uint64_t base, uint64_t size) {
    return pc >= base && pc - base < size;
}

static bool valid_thunks(const BiwaNsoContext* context, uint64_t text_size, uint64_t return_pc) {
    if (context->thunk_count == 0) {
        return true;
    }
    const uint64_t base = context->thunk_base;
    if (!context->thunks || base == 0 || base % 4 != 0 || context->thunk_count > (UINT64_MAX - base) / 4) {
        return false;
    }
    const uint64_t size = context->thunk_count * UINT64_C(4);
    return !in_range(return_pc, base, size) && !in_range(base, context->base, text_size) &&
           !in_range(context->base, base, size);
}

BiwaNsoResult biwa_nso_execute(const BiwaNsoProgram* program, BiwaCpu* cpu, BiwaNsoContext* context,
                               uint64_t return_pc, uint64_t max_blocks) {
    if (!program || !cpu || !context || context->base % 4096 != 0 || !program->blocks || program->block_count == 0 ||
        program->entry >= program->text_size || program->entry % 4 != 0 ||
        program->text_size > UINT64_MAX - context->base || return_pc % 4 != 0 ||
        (return_pc >= context->base && return_pc - context->base < program->text_size) ||
        !find_block(program, program->entry) || !valid_thunks(context, program->text_size, return_pc)) {
        return BIWA_NSO_INVALID_PROGRAM;
    }

    context->fault_address = 0;
    context->svc = 0;
    cpu->pc = context->base + program->entry;
    cpu->x[30] = return_pc;
    bool interpreted = false;
    uint64_t fallthrough = 0;
    while (cpu->pc != return_pc) {
        if (max_blocks == 0) {
            return BIWA_NSO_BLOCK_LIMIT;
        }
        --max_blocks;
        if (cpu->pc % 4 != 0) {
            return BIWA_NSO_MISSING_BLOCK;
        }
        if (in_range(cpu->pc, context->thunk_base, context->thunk_count * UINT64_C(4))) {
            const BiwaGuestThunk thunk = context->thunks[(cpu->pc - context->thunk_base) / 4];
            if (!thunk) {
                return BIWA_NSO_MISSING_BLOCK;
            }
            const BiwaNsoResult result = thunk(cpu, context);
            if (result != BIWA_NSO_OK) {
                return result;
            }
            cpu->pc = cpu->x[30];
            interpreted = false;
            continue;
        }
        if (!in_range(cpu->pc, context->base, program->text_size)) {
            return BIWA_NSO_MISSING_BLOCK;
        }
        const BiwaNsoBlock* block = find_block(program, cpu->pc - context->base);
        BiwaNsoResult result;
        if (block && block->run) {
            interpreted = false;
            result = block->run(cpu, context);
        } else if (context->fallback) {
            const uint64_t pc = cpu->pc;
            result = context->fallback(cpu, context, !interpreted || pc != fallthrough);
            fallthrough = pc + 4;
            interpreted = true;
        } else {
            return BIWA_NSO_MISSING_BLOCK;
        }
        if (result != BIWA_NSO_OK) {
            return result;
        }
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult biwa_nso_run(const BiwaNsoProgram* program, BiwaCpu* cpu, uint64_t return_pc, uint64_t max_blocks) {
    BiwaNsoContext context = {0};
    return biwa_nso_execute(program, cpu, &context, return_pc, max_blocks);
}

BiwaNsoResult biwa_nso_load_store(BiwaCpu* cpu, BiwaNsoContext* context, uint32_t word) {
    if (!biwa_nso_is_load_store(word)) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    const unsigned size = word >> 30;
    const unsigned bytes = 1u << size;
    const unsigned reg = word & 31;
    const uint64_t offset = ((word >> 10) & 0xfff) << size;
    const uint64_t address = sem_xsp(cpu, (word >> 5) & 31) + offset;
    if ((word >> 22) & 1) {
        uint64_t value = 0;
        if (context->read && context->read(context->state, address, &value, bytes)) {
            sem_set_x(cpu, reg, value);
            return BIWA_NSO_OK;
        }
    } else {
        const uint64_t value = sem_x(cpu, reg);
        if (context->write && context->write(context->state, address, &value, bytes)) {
            return BIWA_NSO_OK;
        }
    }
    context->fault_address = address;
    return BIWA_NSO_MEMORY_FAULT;
}

BiwaNsoResult biwa_nso_svc(BiwaCpu* cpu, BiwaNsoContext* context, uint16_t number) {
    sem_clrex(cpu);
    context->svc = number;
    cpu->pc += 4;
    return BIWA_NSO_SUPERVISOR_CALL;
}
