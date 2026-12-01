/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/runtime/flat.h"
#include "revision.h"

const BiwaFlatPort biwa_port = {
    .abi_version = BIWA_FLAT_PORT_ABI,
    .image_id = BIWA_SYNTHETIC_IMAGE,
};
