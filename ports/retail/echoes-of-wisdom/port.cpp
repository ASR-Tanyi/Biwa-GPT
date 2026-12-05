// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/game/launch.h"
#include "biwa/graphics/nvn.h"

const biwa::graphics::FramePipeline biwa::game::kPortPipeline = biwa::graphics::FramePipeline::kClearOnly;

extern "C" BiwaNsoResult biwa_port_nvn_bootstrap(BiwaCpu* cpu, BiwaNsoContext* context) {
    return biwa::graphics::NvnFrame::Bootstrap(cpu, context);
}

extern "C" BiwaNsoResult biwa_port_initialize_graphics(BiwaCpu* cpu, BiwaNsoContext* context) {
    // nv::InitializeGraphics validates and records the transfer buffer before entering its NV driver setup.
    // The NVN adapter owns graphics initialization for this port.
    const auto address = cpu->x[0];
    const auto size = cpu->x[1];
    if (!context->probe(context->state, address, size, true)) {
        context->fault_address = address;
        return BIWA_NSO_MEMORY_FAULT;
    }
    return BIWA_NSO_OK;
}
