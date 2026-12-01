/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <inttypes.h>
#include <stdio.h>

#include "biwa/runtime/flat.h"

extern const BiwaFlatPort biwa_port;
extern const BiwaFlatProgram biwa_program;

int main(void) {
    BiwaCpu cpu = {0};
    const BiwaFlatResult result = biwa_flat_run(&biwa_program, &biwa_port, &cpu, UINT64_C(0x100000));
    if (result != BIWA_FLAT_OK) {
        fprintf(stderr, "Biwa stopped with result %d at guest PC 0x%" PRIx64 "\n", (int)result, cpu.pc);
        return 1;
    }

    printf("x0=%" PRIu64 "\n", cpu.x[0]);
    return 0;
}
