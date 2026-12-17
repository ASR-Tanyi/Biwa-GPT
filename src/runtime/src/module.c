/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/runtime/module.h"

#include "biwa/a64/fp.h"

static size_t lower_bound_block(const BiwaNsoProgram* program, uint64_t offset) {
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
    return first;
}

static const BiwaNsoBlock* find_block(const BiwaNsoProgram* program, uint64_t offset) {
    const size_t first = lower_bound_block(program, offset);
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

typedef struct HostCall {
    BiwaCpu* cpu;
    struct BiwaThread* thread;
} HostCall;

static HostCall pause_guest_fp(BiwaCpu* cpu) {
    struct BiwaThread* const thread = cpu->thread;
    if (!thread || !thread->host_fp || thread->in_host_callback) {
        return (HostCall){0};
    }
    sem_fp_fold(cpu);
    biwa_fp_restore(thread->host_fp);
    thread->in_host_callback = true;
    return (HostCall){cpu, thread};
}

static void resume_guest_fp(HostCall* call) {
    if (call->thread) {
        call->thread->in_host_callback = false;
        biwa_fp_enter(call->cpu);
    }
}

void biwa_nso_call_hook(BiwaCpu* cpu, BiwaNsoHook callback) {
    HostCall call __attribute__((cleanup(resume_guest_fp))) = pause_guest_fp(cpu);
    callback(cpu);
}

BiwaNsoResult biwa_nso_call_callback(BiwaCpu* cpu, BiwaNsoContext* context, BiwaGuestThunk callback) {
    HostCall call __attribute__((cleanup(resume_guest_fp))) = pause_guest_fp(cpu);
    return callback(cpu, context);
}

BiwaNsoResult biwa_nso_fallback(BiwaCpu* cpu, BiwaNsoContext* context, bool new_entry) {
    if (!context->fallback) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    HostCall call __attribute__((cleanup(resume_guest_fp))) = pause_guest_fp(cpu);
    return context->fallback(cpu, context, new_entry);
}

static BiwaNsoResult run_thunk(BiwaCpu* cpu, BiwaNsoContext* context) {
    const BiwaGuestThunk thunk = context->thunks[(cpu->pc - context->thunk_base) / 4];
    if (!thunk) {
        return BIWA_NSO_MISSING_BLOCK;
    }
    const BiwaNsoResult result = biwa_nso_call_callback(cpu, context, thunk);
    if (result == BIWA_NSO_OK) {
        cpu->pc = cpu->x[30];
    }
    return result;
}

static void trace_module_entry(BiwaCpu* cpu, BiwaNsoContext* context) {
    HostCall call __attribute__((cleanup(resume_guest_fp))) = pause_guest_fp(cpu);
    context->trace_module_entry(cpu, context);
}

BiwaNsoResult rt_jump(BiwaCpu* restrict cpu, uint64_t ret) {
    struct BiwaThread* const thread = cpu->thread;
    BiwaNsoContext* const context = thread->context;
    const uint64_t pc = cpu->pc;
    if (pc == ret) {
        return BIWA_NSO_OK;
    }
    if (pc == thread->return_pc) {
        return BIWA_NSO_TRANSFER;
    }
    if (pc % 4 != 0) {
        return BIWA_NSO_MISSING_BLOCK;
    }
    if (in_range(pc, context->thunk_base, context->thunk_count * UINT64_C(4))) {
        if (!biwa_nso_next_block(context)) {
            return BIWA_NSO_BLOCK_LIMIT;
        }
        const BiwaNsoResult result = run_thunk(cpu, context);
        return result == BIWA_NSO_OK && cpu->pc != ret ? BIWA_NSO_TRANSFER : result;
    }
    const BiwaNsoLoadedModule* active = find_module(thread->modules, thread->module_count, pc);
    const BiwaNsoBlock* block = active ? find_block(active->program, pc - active->base) : NULL;
    // A transfer to a different return site or LSDA landing pad retires the C call
    // chain. The dispatcher enters the exact compiled site before considering fallback.
    if (!block || !block->native || block->resume) {
        return BIWA_NSO_TRANSFER;
    }
    if (!biwa_nso_next_block(context)) {
        return BIWA_NSO_BLOCK_LIMIT;
    }
    if (context->trace_module_entry && context->base != active->base) {
        trace_module_entry(cpu, context);
    }
    context->base = active->base;
    [[clang::musttail]] return block->native(cpu, ret);
}

typedef struct RunBinding {
    BiwaCpu* cpu;
    struct BiwaThread* previous;
    BiwaNsoContext* context;
    uint64_t* previous_budget;
    BiwaFpEnvironment host_fp;
} RunBinding;

static void restore_binding(RunBinding* binding) {
    sem_fp_fold(binding->cpu);
    biwa_fp_restore(&binding->host_fp);
    binding->cpu->thread = binding->previous;
    binding->context->block_budget = binding->previous_budget;
}

static BiwaNsoResult run_slice(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                               BiwaNsoContext* context, uint64_t return_pc, uint64_t* remaining) {
    RunBinding binding __attribute__((cleanup(restore_binding))) = {
        cpu, cpu->thread, context, context->block_budget, biwa_fp_save()
    };
    struct BiwaThread thread = {
        .context = context, .modules = modules, .module_count = count, .return_pc = return_pc, .host_fp = &binding.host_fp
    };
    cpu->thread = &thread;
    context->block_budget = remaining;
    biwa_fp_enter(cpu);
    const BiwaNsoLoadedModule* active = NULL;
    bool interpreted = false;
    uint64_t fallthrough = 0;
    // The block table is immutable for the slice. Cache one interval of
    // absolute guest PCs strictly between compiled sites in a single module.
    uint64_t gap_begin = 0, gap_end = 0;
    while (cpu->pc != return_pc) {
        if (!biwa_nso_next_block(context)) {
            return BIWA_NSO_BLOCK_LIMIT;
        }
        if (cpu->pc % 4 != 0) {
            return BIWA_NSO_MISSING_BLOCK;
        }
        if (in_range(cpu->pc, context->thunk_base, context->thunk_count * UINT64_C(4))) {
            const BiwaNsoResult result = run_thunk(cpu, context);
            if (result != BIWA_NSO_OK) {
                return result;
            }
            interpreted = false;
            continue;
        }
        if (!active || !in_range(cpu->pc, active->base, active->program->text_size)) {
            active = find_module(modules, count, cpu->pc);
            if (!active) {
                return BIWA_NSO_MISSING_BLOCK;
            }
            if (context->trace_module_entry) {
                trace_module_entry(cpu, context);
            }
            interpreted = false;
        }
        context->base = active->base;
        const BiwaNsoBlock* block = NULL;
        if (cpu->pc < gap_begin || cpu->pc >= gap_end) {
            const BiwaNsoProgram* program = active->program;
            const uint64_t offset = cpu->pc - active->base;
            const size_t next = lower_bound_block(program, offset);
            if (next < program->block_count && program->blocks[next].offset == offset) {
                block = &program->blocks[next];
            } else {
                gap_begin = active->base + (next ? program->blocks[next - 1].offset + 1 : 0);
                const uint64_t end = next < program->block_count ? program->blocks[next].offset : program->text_size;
                gap_end = active->base + (end < program->text_size ? end : program->text_size);
            }
        }
        BiwaNsoResult result;
        if (block && (block->native || block->run)) {
            interpreted = false;
            result = block->native ? block->native(cpu, return_pc) : block->run(cpu, context);
        } else if (context->fallback) {
            const uint64_t pc = cpu->pc;
            result = biwa_nso_fallback(cpu, context, !interpreted || pc != fallthrough);
            fallthrough = pc + 4;
            interpreted = true;
        } else {
            return BIWA_NSO_MISSING_BLOCK;
        }
        if (result != BIWA_NSO_OK && result != BIWA_NSO_TRANSFER) {
            return result;
        }
    }
    return BIWA_NSO_OK;
}

static BiwaNsoResult run_entry(const BiwaNsoLoadedModule* modules, size_t count, uint64_t entry, BiwaCpu* cpu,
                               BiwaNsoContext* context, uint64_t return_pc, uint64_t* remaining) {
    cpu->pc = entry;
    cpu->x[30] = return_pc;
    if (!context->reschedule) {
        return run_slice(modules, count, cpu, context, return_pc, remaining);
    }

    BiwaCpu* current = cpu;
    const uint64_t quantum = 8192;
    for (;;) {
        const uint64_t granted = remaining && *remaining < quantum ? *remaining : quantum;
        uint64_t budget = granted;
        const BiwaNsoResult result = run_slice(modules, count, current, context, return_pc, &budget);
        if (remaining) {
            *remaining -= granted - budget;
        }
        const bool returned = result == BIWA_NSO_OK && current != cpu;
        const bool preempted = result == BIWA_NSO_BLOCK_LIMIT && budget == 0 && (!remaining || *remaining != 0);
        const bool yielded = result == BIWA_NSO_YIELD && (!remaining || *remaining != 0);
        if (!returned && !preempted && !yielded) {
            if (current != cpu) {
                *cpu = *current;
            }
            return result == BIWA_NSO_YIELD ? BIWA_NSO_BLOCK_LIMIT : result;
        }
        BiwaCpu* const next = context->reschedule(context->state, current, returned);
        if (!next) {
            return BIWA_NSO_NO_RUNNABLE_THREAD;
        }
        current = next;
    }
}

BiwaNsoResult biwa_nso_execute_startup(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                                       BiwaNsoContext* context, uint64_t return_pc, uint64_t max_blocks,
                                       BiwaNsoStartup* startup) {
    if (startup) {
        startup->completed = 0;
    }
    const size_t entry_module = startup ? startup->entry_module : 0;
    if (!modules || entry_module >= count || !cpu || !context || return_pc % 4 != 0 ||
        !valid_thunks(context, return_pc) || !valid_modules(modules, count, context, return_pc) ||
        (startup && startup->count && !startup->initializers)) {
        return BIWA_NSO_INVALID_PROGRAM;
    }
    const BiwaNsoLoadedModule* active = &modules[entry_module];
    const BiwaNsoProgram* program = active->program;
    if (program->entry >= program->text_size || program->text_size - program->entry < 4 ||
        program->entry % 4 != 0 || !find_block(program, program->entry)) {
        return BIWA_NSO_INVALID_PROGRAM;
    }
    context->fault_address = 0;
    context->svc = 0;
    uint64_t* remaining = max_blocks == 0 ? NULL : &max_blocks;

    if (startup && startup->count) {
        for (size_t i = 0; i < startup->count; ++i) {
            const uint64_t pc = startup->initializers[i];
            const BiwaNsoLoadedModule* owner = find_module(modules, count, pc);
            if (!owner || pc % 4 != 0 || owner->program->text_size - (pc - owner->base) < 4) {
                return BIWA_NSO_INVALID_PROGRAM;
            }
        }

        BiwaCpu entry_state = *cpu;
        sem_clrex(&entry_state);
        for (size_t i = 0; i < startup->count; ++i) {
            const uint64_t pc = startup->initializers[i];
            *cpu = entry_state;
            const BiwaNsoResult result = run_entry(modules, count, pc, cpu, context, return_pc, remaining);
            if (result != BIWA_NSO_OK) {
                return result;
            }
            // Thread-local and FP state survive initializer returns.
            entry_state.tpidr_el0 = cpu->tpidr_el0;
            entry_state.fpcr = cpu->fpcr;
            entry_state.fpsr = cpu->fpsr;
            ++startup->completed;
        }
        *cpu = entry_state;
    }

    return run_entry(modules, count, active->base + program->entry, cpu, context, return_pc, remaining);
}

BiwaNsoResult biwa_nso_execute_modules(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                                       BiwaNsoContext* context, uint64_t return_pc, uint64_t max_blocks) {
    return biwa_nso_execute_startup(modules, count, cpu, context, return_pc, max_blocks, NULL);
}

BiwaNsoResult biwa_nso_resume(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                               BiwaNsoContext* context, uint64_t return_pc) {
    if (!modules || !count || !cpu || !context || return_pc % 4 != 0 ||
        !valid_thunks(context, return_pc) || !valid_modules(modules, count, context, return_pc)) {
        return BIWA_NSO_INVALID_PROGRAM;
    }
    return run_slice(modules, count, cpu, context, return_pc, NULL);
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
    biwa_nso_clear_exclusive(cpu, context);
    context->svc = number;
    cpu->pc += 4;
    if (!context->supervisor_call) {
        return BIWA_NSO_SUPERVISOR_CALL;
    }
    HostCall call __attribute__((cleanup(resume_guest_fp))) = pause_guest_fp(cpu);
    const BiwaNsoResult result = context->supervisor_call(cpu, context, number);
    if (result == BIWA_NSO_OK || result == BIWA_NSO_YIELD) {
        context->svc = 0;
    }
    return result;
}

bool biwa_nso_read_counter(BiwaCpu* cpu, const BiwaNsoContext* context, unsigned reg) {
    if (!context->read_counter || reg > 31) {
        return false;
    }
    HostCall call __attribute__((cleanup(resume_guest_fp))) = pause_guest_fp(cpu);
    sem_set_x(cpu, reg, context->read_counter(context->state));
    return true;
}
