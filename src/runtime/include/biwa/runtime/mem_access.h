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

#ifdef BIWA_NSO_MEMORY_BACKEND
#include BIWA_NSO_MEMORY_BACKEND
#endif

#ifndef BIWA_MEM_LOAD
#define BIWA_MEM_LOAD(ctx, address, data, bytes) biwa_checked_read(ctx, address, data, bytes)
#endif
#ifndef BIWA_MEM_STORE
#define BIWA_MEM_STORE(ctx, address, data, bytes) biwa_checked_write(ctx, address, data, bytes)
#endif

#endif /* BIWA_RUNTIME_MEM_ACCESS_H */
