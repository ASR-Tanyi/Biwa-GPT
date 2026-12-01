/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/runtime/flat.h"
#include "revision.h"

static void replace_function(BiwaCpu* cpu) {
    cpu->x[0] = 7;
}

const BiwaFlatPort biwa_port = {
    .abi_version = BIWA_FLAT_PORT_ABI,
    .image_id = BIWA_SYNTHETIC_IMAGE,
    .takeover = replace_function,
};
