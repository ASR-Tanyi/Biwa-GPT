/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef BIWA_A64_PATCH_H
#define BIWA_A64_PATCH_H

#include <stdint.h>

typedef struct BiwaCodePatch {
    uint64_t offset;
    uint32_t expected;
    uint32_t replacement;
} BiwaCodePatch;

#endif /* BIWA_A64_PATCH_H */
