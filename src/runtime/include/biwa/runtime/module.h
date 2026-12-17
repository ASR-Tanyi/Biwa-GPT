/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef BIWA_RUNTIME_MODULE_H
#define BIWA_RUNTIME_MODULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "biwa/a64/cpu.h"
#include "biwa/a64/patch.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BiwaNsoResult {
    BIWA_NSO_OK,
    BIWA_NSO_INVALID_PROGRAM,
    BIWA_NSO_MISSING_BLOCK,
    BIWA_NSO_BLOCK_LIMIT,
    BIWA_NSO_MEMORY_FAULT,
    BIWA_NSO_UNSUPPORTED_INSTRUCTION,
    BIWA_NSO_SUPERVISOR_CALL,
    BIWA_NSO_HOST_CALLBACK_FAILED,
    BIWA_NSO_TRANSFER, /* Internal result. Retire native continuations and dispatch the current PC. */
    BIWA_NSO_YIELD,    /* The current thread has reached a scheduling point. */
    BIWA_NSO_NO_RUNNABLE_THREAD,
    BIWA_NSO_THREAD_EXIT,
    BIWA_NSO_WINDOW_CLOSED
} BiwaNsoResult;

typedef struct BiwaNsoContext BiwaNsoContext;
typedef void (*BiwaNsoHook)(BiwaCpu* cpu);
typedef BiwaNsoResult (*BiwaGuestThunk)(BiwaCpu* cpu, BiwaNsoContext* context);
typedef BiwaNsoResult (*BiwaNsoNative)(BiwaCpu* cpu, uint64_t ret);

typedef struct BiwaMemorySpan {
    uint64_t begin;
    uint64_t end;
} BiwaMemorySpan;

/* Concurrent runners hold the memory lock across access and cached-span lookup. */
typedef struct BiwaFastmem {
    uint8_t* base;
    BiwaMemorySpan readable;
    BiwaMemorySpan writable;
    BiwaMemorySpan reservation;
} BiwaFastmem;

/* One process budget shared by otherwise independent dispatch contexts. */
typedef struct BiwaNsoControl {
    uint64_t remaining;
    bool limited;
    bool stopped;
} BiwaNsoControl;

static inline bool biwa_nso_stopped(const BiwaNsoControl* control) {
    return __atomic_load_n(&control->stopped, __ATOMIC_ACQUIRE);
}

static inline void biwa_nso_stop(BiwaNsoControl* control) {
    __atomic_store_n(&control->stopped, true, __ATOMIC_RELEASE);
}

static inline void biwa_invalidate_reservation(BiwaMemorySpan* reservation, uint64_t address, size_t size) {
    if (size != 0 && address < reservation->end && reservation->begin < address + size) {
        reservation->end = 0;
    }
}

typedef struct BiwaWindowCrop {
    int32_t x, y;
    uint32_t width, height;
} BiwaWindowCrop;

typedef struct BiwaPadState {
    uint64_t buttons;
    int32_t sticks[4];  /* Left X/Y, right X/Y. Positive Y points up. */
} BiwaPadState;

struct BiwaNsoContext {
    uint64_t base;
    void* state;
    bool (*read)(void* state, uint64_t address, void* out, size_t size);
    bool (*write)(void* state, uint64_t address, const void* data, size_t size);
    BiwaNsoResult (*fallback)(BiwaCpu* cpu, BiwaNsoContext* context, bool new_entry);
    uint64_t fault_address;
    uint16_t svc;
    void* port_data; /* Trusted per-run state supplied by the launcher. */
    uint64_t thunk_base;
    const BiwaGuestThunk* thunks; /* Four-byte guest slots. Host pointers stay in this table. */
    size_t thunk_count;
    /* Probe a whole readable or writable guest range without copying it. */
    bool (*probe)(void* state, uint64_t address, size_t size, bool writable);
    /* Reservation callbacks for this dispatch context. Read sets a reservation on success. An exclusive
       write consumes a matching reservation. Return false for a memory fault, or true with
       stored=false if the reservation was invalidated. Ordinary writes must invalidate
       overlapping reservations, including when the replacement bytes match. */
    bool (*read_exclusive)(void* state, uint64_t address, void* out, size_t size);
    bool (*write_exclusive)(void* state, uint64_t address, const void* data, size_t size, bool* stored);
    /* Called after PC advances. BIWA_NSO_OK resumes guest code. Return
       BIWA_NSO_SUPERVISOR_CALL to report an unhandled or terminal SVC. */
    BiwaNsoResult (*supervisor_call)(BiwaCpu* cpu, BiwaNsoContext* context, uint16_t number);
    uint64_t* block_budget; /* Set by the dispatcher while running compiled blocks. */
    uint64_t (*read_counter)(void* state); /* Monotonic guest system ticks at 19.2 MHz. */
    /* Optional cooperative scheduler. Returns a CPU at a saved guest PC, or null if none can run. */
    BiwaCpu* (*reschedule)(void* state, BiwaCpu* current, bool returned);
    BiwaFastmem* fastmem;
    /* On a cache miss, validate the whole span and cache its mapping for this access mode. */
    bool (*resolve_fastmem)(void* state, uint64_t address, size_t size, bool writable);
    void (*enter_fastmem)(void* state);
    void (*leave_fastmem)(void* state, uint64_t address, size_t written);
    bool (*read_ordered)(void* state, uint64_t address, void* out, size_t size);
    bool (*write_ordered)(void* state, uint64_t address, const void* data, size_t size);
    void (*clear_exclusive)(void* state);
    BiwaNsoControl* control;
    void (*trace_module_entry)(const BiwaCpu* cpu, BiwaNsoContext* context);
    void (*trace_nvn)(const BiwaCpu* cpu, BiwaNsoContext* context, const char* procedure, const char* issue, bool lookup);
    BiwaWindowCrop (*producer_crop)(void* state, uint32_t slot);
    bool (*publish_npad)(void* state, const BiwaPadState* pad);
    bool trace_nvn_calls;  /* Include successful graphics calls in the structured trace. */
};

static inline void biwa_nso_clear_exclusive(BiwaCpu* cpu, const BiwaNsoContext* context) {
    cpu->excl.valid = 0;
    if (context->clear_exclusive) {
        context->clear_exclusive(context->state);
    }
}

static inline bool biwa_nso_next_block(BiwaNsoContext* ctx) {
    if (ctx->control) {
        if (biwa_nso_stopped(ctx->control)) {
            return false;
        }
        if (ctx->control->limited) {
            uint64_t left = __atomic_load_n(&ctx->control->remaining, __ATOMIC_RELAXED);
            do {
                if (left == 0) {
                    return false;
                }
            } while (!__atomic_compare_exchange_n(&ctx->control->remaining, &left, left - 1, true,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED));
        }
    }
    if (ctx->block_budget) {
        if (*ctx->block_budget == 0) {
            return false;
        }
        --*ctx->block_budget;
    }
    return true;
}

typedef struct BiwaNsoBlock {
    uint64_t offset;
    BiwaNsoResult (*run)(BiwaCpu* cpu, BiwaNsoContext* context);
    BiwaNsoNative native;
    bool resume; /* A call return address or a guest exception landing pad. */
} BiwaNsoBlock;

typedef struct BiwaNsoProgram {
    uint64_t entry;
    uint64_t text_size;
    const BiwaNsoBlock* blocks; /* Generated table, sorted by offset. */
    size_t block_count;
    uint8_t build_id[32];
    uint8_t sha256[32];
    const BiwaCodePatch* patches;  /* Sorted, non-overlapping edits to the pinned image. */
    size_t patch_count;
} BiwaNsoProgram;

typedef struct BiwaNsoLoadedModule {
    const BiwaNsoProgram* program;
    uint64_t base;
} BiwaNsoLoadedModule;

struct BiwaThread {
    BiwaNsoContext* context;
    const BiwaNsoLoadedModule* modules;
    size_t module_count;
    uint64_t return_pc;
    unsigned native_depth;
    const struct BiwaFpEnvironment* host_fp;
    bool in_host_callback;
};

/* Cap non-tail native recursion independently of the guest stack and dispatch budget. The
   dispatcher can resume at the guest callee with full architectural state when this fills. */
static inline bool biwa_nso_push_call(BiwaCpu* cpu) {
    if (cpu->thread->native_depth == 128) {
        return false;
    }
    ++cpu->thread->native_depth;
    return true;
}

static inline void biwa_nso_pop_call(BiwaCpu* cpu) { --cpu->thread->native_depth; }

BiwaNsoResult rt_jump(BiwaCpu* cpu, uint64_t ret);
void biwa_nso_call_hook(BiwaCpu* cpu, BiwaNsoHook callback);
BiwaNsoResult biwa_nso_call_callback(BiwaCpu* cpu, BiwaNsoContext* context, BiwaGuestThunk callback);
BiwaNsoResult biwa_nso_fallback(BiwaCpu* cpu, BiwaNsoContext* context, bool new_entry);

typedef struct BiwaNsoStartup {
    const uint64_t* initializers;  /* Resolved guest PCs in invocation order. */
    size_t count;
    size_t completed;  /* Number of initializers that returned successfully. */
    size_t entry_module;  /* Index of the NSO that receives startup, zero by default. */
} BiwaNsoStartup;

/* Runs initializers before starting the selected module, with one shared block budget. Zero means unlimited. */
BiwaNsoResult biwa_nso_execute_startup(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                                       BiwaNsoContext* context, uint64_t return_pc, uint64_t max_blocks,
                                       BiwaNsoStartup* startup);

/* Enters modules[0]. During dispatch, context->base is the active code module's guest base.
   A companion with no compiled blocks runs through the checked fallback. */
BiwaNsoResult biwa_nso_execute_modules(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                                       BiwaNsoContext* context, uint64_t return_pc, uint64_t max_blocks);

/* Enters a created guest thread at its saved PC, including an interpreted entry. */
BiwaNsoResult biwa_nso_resume(const BiwaNsoLoadedModule* modules, size_t count, BiwaCpu* cpu,
                               BiwaNsoContext* context, uint64_t return_pc);

/* Executes with virtual guest PCs and an aligned return_pc outside the module's text.
   The caller owns the context and any checked memory supplied through it. */
BiwaNsoResult biwa_nso_execute(const BiwaNsoProgram* program, BiwaCpu* cpu, BiwaNsoContext* context,
                               uint64_t return_pc, uint64_t max_blocks);

/* Standalone zero-based execution for existing module fixtures. */
BiwaNsoResult biwa_nso_run(const BiwaNsoProgram* program, BiwaCpu* cpu, uint64_t return_pc, uint64_t max_blocks);

/* Checked general-register, SIMD/FP, ordered and exclusive accesses and DC ZVA. For a
   literal load, cpu->pc is its guest instruction address. This helper leaves the PC unchanged.
   Memory callbacks validate the complete span and leave guest memory unchanged on failure. */
bool biwa_nso_is_load_store(uint32_t word);
BiwaNsoResult biwa_nso_load_store(BiwaCpu* cpu, BiwaNsoContext* context, uint32_t word);
/* Ordered accesses emitted with the decoded form and operand fields fixed at lift time. */
BiwaNsoResult biwa_nso_ordered_access(BiwaCpu* cpu, BiwaNsoContext* ctx, bool store, bool exclusive, bool pair,
                                      unsigned rn, unsigned rt, unsigned rt2, unsigned rs, unsigned bytes);
BiwaNsoResult biwa_nso_svc(BiwaCpu* cpu, BiwaNsoContext* context, uint16_t number);
bool biwa_nso_read_counter(BiwaCpu* cpu, const BiwaNsoContext* context, unsigned reg);

#ifdef __cplusplus
}
#endif

#endif
