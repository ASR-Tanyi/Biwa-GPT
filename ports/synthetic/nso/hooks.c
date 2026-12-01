/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/a64/cpu.h"

void biwa_port_add_bonus(BiwaCpu* cpu) {
    cpu->x[0] += 4;
}

void biwa_port_replace_function(BiwaCpu* cpu) {
    cpu->x[0] = 7;
}
