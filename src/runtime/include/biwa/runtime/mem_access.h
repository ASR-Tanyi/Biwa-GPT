/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef BIWA_RUNTIME_MEM_ACCESS_H
#define BIWA_RUNTIME_MEM_ACCESS_H

#include "biwa/runtime/module.h"

/* A backend must check the full span and leave guest memory unchanged on a failed store.
   Pairs use one access. The generated code commits register writes only after success. */
static inline bool biwa_checked_read(BiwaNsoContext* ctx, uint64_t address, void* data, size_t size) {
    return size != 0 && size - 1 <= UINT64_MAX - address && ctx->read &&
           ctx->read(ctx->state, address, data, size);
}

static inline bool biwa_checked_write(BiwaNsoContext* ctx, uint64_t address, const void* data, size_t size) {
    return size != 0 && size - 1 <= UINT64_MAX - address && ctx->write &&
           ctx->write(ctx->state, address, data, size);
}

/* Use volatile only for the guest bytes. The buffers are local to the current instruction. */
typedef uint8_t BiwaUnaligned8 __attribute__((aligned(1), may_alias));
typedef uint16_t BiwaUnaligned16 __attribute__((aligned(1), may_alias));
typedef uint32_t BiwaUnaligned32 __attribute__((aligned(1), may_alias));
typedef uint64_t BiwaUnaligned64 __attribute__((aligned(1), may_alias));
typedef uint64_t BiwaUnaligned128 __attribute__((vector_size(16), aligned(1), may_alias));

static inline uint8_t* biwa_fastmem_address(BiwaNsoContext* ctx, uint64_t address, size_t size, bool writable) {
    BiwaFastmem* const memory = ctx->fastmem;
    const BiwaMemorySpan span = writable ? memory->writable : memory->readable;
    if ((address < span.begin || address >= span.end || size > span.end - address) &&
        (!ctx->resolve_fastmem || !ctx->resolve_fastmem(ctx->state, address, size, writable))) {
        return NULL;
    }
    return memory->base + address;
}

static inline bool biwa_fastmem_read(BiwaNsoContext* ctx, uint64_t address, void* data, size_t size) {
    if (!ctx->fastmem || size == 0 || size > 32 || (size & (size - 1)) != 0) {
        return biwa_checked_read(ctx, address, data, size);
    }
    if (ctx->enter_fastmem) {
        ctx->enter_fastmem(ctx->state);
    }
    const uint8_t* const source = biwa_fastmem_address(ctx, address, size, false);
    if (!source) {
        if (ctx->leave_fastmem) {
            ctx->leave_fastmem(ctx->state, address, 0);
        }
        return false;
    }
    switch (size) {
        case 1: *(BiwaUnaligned8*)data = *(const volatile BiwaUnaligned8*)source; break;
        case 2: *(BiwaUnaligned16*)data = *(const volatile BiwaUnaligned16*)source; break;
        case 4: *(BiwaUnaligned32*)data = *(const volatile BiwaUnaligned32*)source; break;
        case 8: *(BiwaUnaligned64*)data = *(const volatile BiwaUnaligned64*)source; break;
        case 16:
        case 32:
            for (size_t i = 0; i < size; i += 16) {
                *(BiwaUnaligned128*)((uint8_t*)data + i) = *(const volatile BiwaUnaligned128*)(source + i);
            }
            break;
    }
    if (ctx->leave_fastmem) {
        ctx->leave_fastmem(ctx->state, address, 0);
    }
    return true;
}

static inline bool biwa_fastmem_write(BiwaNsoContext* ctx, uint64_t address, const void* data, size_t size) {
    if (!ctx->fastmem || size == 0 || size > 64 || (size & (size - 1)) != 0) {
        return biwa_checked_write(ctx, address, data, size);
    }
    if (ctx->enter_fastmem) {
        ctx->enter_fastmem(ctx->state);
    }
    uint8_t* const target = biwa_fastmem_address(ctx, address, size, true);
    if (!target) {
        if (ctx->leave_fastmem) {
            ctx->leave_fastmem(ctx->state, address, 0);
        }
        return false;
    }
    switch (size) {
        case 1: *(volatile BiwaUnaligned8*)target = *(const BiwaUnaligned8*)data; break;
        case 2: *(volatile BiwaUnaligned16*)target = *(const BiwaUnaligned16*)data; break;
        case 4: *(volatile BiwaUnaligned32*)target = *(const BiwaUnaligned32*)data; break;
        case 8: *(volatile BiwaUnaligned64*)target = *(const BiwaUnaligned64*)data; break;
        case 16:
        case 32:
        case 64:
            for (size_t i = 0; i < size; i += 16) {
                *(volatile BiwaUnaligned128*)(target + i) = *(const BiwaUnaligned128*)((const uint8_t*)data + i);
            }
            break;
    }
    if (ctx->leave_fastmem) {
        ctx->leave_fastmem(ctx->state, address, size);
    } else {
        biwa_invalidate_reservation(&ctx->fastmem->reservation, address, size);
    }
    return true;
}

#ifdef BIWA_NSO_MEMORY_BACKEND
#include BIWA_NSO_MEMORY_BACKEND
#endif

#ifndef BIWA_MEM_LOAD
#define BIWA_MEM_LOAD(ctx, address, data, bytes) biwa_fastmem_read(ctx, address, data, bytes)
#endif
#ifndef BIWA_MEM_STORE
#define BIWA_MEM_STORE(ctx, address, data, bytes) biwa_fastmem_write(ctx, address, data, bytes)
#endif

#endif /* BIWA_RUNTIME_MEM_ACCESS_H */
