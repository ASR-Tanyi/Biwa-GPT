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

static bool valid_thunks(const BiwaNsoContext* context, uint64_t return_pc) {
    if (context->thunk_count == 0) {
        return true;
    }
    const uint64_t base = context->thunk_base;
    return context->thunks && base != 0 && base % 4 == 0 && context->thunk_count <= (UINT64_MAX - base) / 4 &&
           !in_range(return_pc, base, context->thunk_count * UINT64_C(4));
}

static bool valid_modules(const BiwaNsoLoadedModule* modules, size_t count, const BiwaNsoContext* context,
                          uint64_t return_pc) {
    const uint64_t thunk_size = context->thunk_count * UINT64_C(4);
    for (size_t i = 0; i < count; ++i) {
        const BiwaNsoProgram* program = modules[i].program;
        const uint64_t base = modules[i].base;
        if (!program || (program->block_count && !program->blocks) || base % 4096 != 0 || program->text_size == 0 ||
            program->text_size > UINT64_MAX - base || in_range(return_pc, base, program->text_size) ||
            (thunk_size && (in_range(context->thunk_base, base, program->text_size) ||
                            in_range(base, context->thunk_base, thunk_size)))) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            const uint64_t previous_base = modules[j].base;
            if (in_range(base, previous_base, modules[j].program->text_size) ||
                in_range(previous_base, base, program->text_size)) {
                return false;
            }
        }
    }
    return true;
}

static const BiwaNsoLoadedModule* find_module(const BiwaNsoLoadedModule* modules, size_t count, uint64_t pc) {
    for (size_t i = 0; i < count; ++i) {
        if (in_range(pc, modules[i].base, modules[i].program->text_size)) {
            return &modules[i];
        }
    }
    return NULL;
}

BiwaNsoResult biwa_nso_execute_modules(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                                       BiwaNsoContext* context, uint64_t return_pc, uint64_t max_blocks) {
    if (!modules || count == 0 || !cpu || !context || return_pc % 4 != 0 ||
        !valid_thunks(context, return_pc) || !valid_modules(modules, count, context, return_pc)) {
        return BIWA_NSO_INVALID_PROGRAM;
    }
    const BiwaNsoProgram* main = modules[0].program;
    if (main->entry >= main->text_size || main->entry % 4 != 0 || !find_block(main, main->entry)) {
        return BIWA_NSO_INVALID_PROGRAM;
    }

    context->fault_address = 0;
    context->svc = 0;
    const BiwaNsoLoadedModule* active = modules;
    context->base = active->base;
    cpu->pc = active->base + main->entry;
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
        if (!in_range(cpu->pc, active->base, active->program->text_size)) {
            active = find_module(modules, count, cpu->pc);
            if (!active) {
                return BIWA_NSO_MISSING_BLOCK;
            }
            interpreted = false;
        }
        context->base = active->base;
        const BiwaNsoBlock* block = find_block(active->program, cpu->pc - active->base);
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

BiwaNsoResult biwa_nso_execute(const BiwaNsoProgram* program, BiwaCpu* cpu, BiwaNsoContext* context,
                               uint64_t return_pc, uint64_t max_blocks) {
    if (!context) {
        return BIWA_NSO_INVALID_PROGRAM;
    }
    const BiwaNsoLoadedModule module = {.program = program, .base = context->base};
    return biwa_nso_execute_modules(&module, 1, cpu, context, return_pc, max_blocks);
}

BiwaNsoResult biwa_nso_run(const BiwaNsoProgram* program, BiwaCpu* cpu, uint64_t return_pc, uint64_t max_blocks) {
    BiwaNsoContext context = {0};
    return biwa_nso_execute(program, cpu, &context, return_pc, max_blocks);
}

BiwaNsoResult biwa_nso_svc(BiwaCpu* cpu, BiwaNsoContext* context, uint16_t number) {
    sem_clrex(cpu);
    context->svc = number;
    cpu->pc += 4;
    return BIWA_NSO_SUPERVISOR_CALL;
}
