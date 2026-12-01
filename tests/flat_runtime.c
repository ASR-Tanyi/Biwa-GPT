/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <stdio.h>

#include "biwa/runtime/flat.h"

extern const BiwaFlatProgram biwa_program;

static void change_argument(BiwaCpu* cpu) {
    cpu->x[0] = cpu->pc == 4 ? 100 : 0;
    cpu->pc = 0x100;
}

static void change_return(BiwaCpu* cpu) {
    cpu->x[30] = 0x120;
}

static int check(int condition, const char* message) {
    if (!condition) {
        fprintf(stderr, "%s\n", message);
        return 1;
    }
    return 0;
}

int main(void) {
    const uint64_t return_pc = 0x100000;
    BiwaCpu cpu = {.pc = 0x88, .x = {[0] = 5, [30] = 6}, .nzcv = 0xf0000000u};
    const BiwaFlatHookBinding valid[] = {{4, change_argument}};
    const BiwaFlatHookBinding duplicate[] = {{4, change_argument}, {4, change_argument}};
    const BiwaFlatHookBinding unaligned[] = {{2, change_argument}};
    const BiwaFlatHookBinding out_of_range[] = {{12, change_argument}};
    const BiwaFlatHookBinding missing_callback[] = {{0, NULL}};
    BiwaFlatPort port = {.abi_version = BIWA_FLAT_PORT_ABI, .image_id = biwa_program.image_id ^ 1};

    int failed = check(biwa_flat_run(&biwa_program, &port, &cpu, return_pc) == BIWA_FLAT_IMAGE_MISMATCH,
                       "Stale fixture should be rejected");
    port.image_id = biwa_program.image_id;
    port.hook_count = 1;
    failed |= check(biwa_flat_run(&biwa_program, &port, &cpu, return_pc) == BIWA_FLAT_INVALID_PORT,
                    "Missing hook table should be rejected");

    const BiwaFlatHookBinding* invalid[] = {unaligned, out_of_range, missing_callback};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        port.hooks = invalid[i];
        failed |= check(biwa_flat_run(&biwa_program, &port, &cpu, return_pc) == BIWA_FLAT_INVALID_PORT,
                        "Invalid hook should be rejected");
    }
    port.hooks = duplicate;
    port.hook_count = 2;
    failed |= check(biwa_flat_run(&biwa_program, &port, &cpu, return_pc) == BIWA_FLAT_INVALID_PORT,
                    "Duplicate hook offsets should be rejected");
    port.hooks = valid;
    port.hook_count = 1;
    ++port.abi_version;
    failed |= check(biwa_flat_run(&biwa_program, &port, &cpu, return_pc) == BIWA_FLAT_INVALID_PORT,
                    "Unknown ABI should be rejected");
    failed |= check(cpu.pc == 0x88 && cpu.x[0] == 5 && cpu.x[30] == 6,
                    "Rejected ports should leave CPU state untouched");

    port.abi_version = BIWA_FLAT_PORT_ABI;
    failed |= check(biwa_flat_run(&biwa_program, &port, &cpu, return_pc) == BIWA_FLAT_OK &&
                    cpu.pc == return_pc && cpu.x[0] == 122 && cpu.nzcv == 0,
                    "A pre-instruction hook should observe the bound PC and let the instruction run");
    port.takeover = change_return;
    failed |= check(biwa_flat_run(&biwa_program, &port, &cpu, return_pc) == BIWA_FLAT_UNEXPECTED_RETURN &&
                    cpu.pc == 0x120 && cpu.x[0] == 122,
                    "A takeover should skip the body and report a changed return target");
    return failed;
}
