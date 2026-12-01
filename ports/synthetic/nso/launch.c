/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <inttypes.h>
#include <stdio.h>

#include "biwa/runtime/module.h"

extern const BiwaNsoProgram biwa_nso_program;

int main(void) {
    BiwaCpu cpu = {.x = {20, 0x90}};
    const BiwaNsoResult result = biwa_nso_run(&biwa_nso_program, &cpu, UINT64_C(0x100000), 32);
    if (result != BIWA_NSO_OK) {
        fprintf(stderr, "Biwa stopped with result %d at main+0x%" PRIx64 "\n", (int)result, cpu.pc);
        return 1;
    }

    printf("x0=%" PRIu64 "\n", cpu.x[0]);
    return 0;
}
