/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/runtime/flat.h"

BiwaFlatResult biwa_flat_run(const BiwaFlatProgram* program, const BiwaFlatPort* port,
                             BiwaCpu* cpu, uint64_t return_pc) {
    if (!program || !cpu || !program->entry || program->text_size == 0 || program->text_size % 4 != 0) {
        return BIWA_FLAT_INVALID_PROGRAM;
    }
    if (!port || port->abi_version != BIWA_FLAT_PORT_ABI || (port->hook_count && !port->hooks) ||
        port->hook_count > program->text_size / 4) {
        return BIWA_FLAT_INVALID_PORT;
    }
    if (program->image_id != port->image_id) {
        return BIWA_FLAT_IMAGE_MISMATCH;
    }
    for (size_t i = 0; i < port->hook_count; ++i) {
        const BiwaFlatHookBinding* hook = &port->hooks[i];
        if (!hook->callback || hook->offset % 4 != 0 || hook->offset >= program->text_size ||
            (i > 0 && port->hooks[i - 1].offset >= hook->offset)) {
            return BIWA_FLAT_INVALID_PORT;
        }
    }

    cpu->pc = 0;
    cpu->x[30] = return_pc;
    if (port->takeover) {
        port->takeover(cpu);
        cpu->pc = cpu->x[30];
    } else {
        program->entry(cpu, port);
    }
    return cpu->pc == return_pc ? BIWA_FLAT_OK : BIWA_FLAT_UNEXPECTED_RETURN;
}

void biwa_flat_before_instruction(BiwaCpu* cpu, const BiwaFlatPort* port, uint64_t offset) {
    cpu->pc = offset;
    for (size_t i = 0; i < port->hook_count; ++i) {
        if (port->hooks[i].offset == offset) {
            port->hooks[i].callback(cpu);
            cpu->pc = offset;
            return;
        }
        if (port->hooks[i].offset > offset) {
            return;
        }
    }
}
