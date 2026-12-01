/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/runtime/flat.h"
#include "revision.h"

static void set_argument(BiwaCpu* cpu) {
    cpu->x[0] = 100;
}

static const BiwaFlatHookBinding hooks[] = {
    {.offset = 4, .callback = set_argument},
};

const BiwaFlatPort biwa_port = {
    .abi_version = BIWA_FLAT_PORT_ABI,
    .image_id = BIWA_SYNTHETIC_IMAGE,
    .hooks = hooks,
    .hook_count = sizeof(hooks) / sizeof(hooks[0]),
};
