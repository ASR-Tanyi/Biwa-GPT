// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/game/launch.h"
#include "biwa/graphics/nvn.h"

const biwa::graphics::FramePipeline biwa::game::kPortPipeline = biwa::graphics::FramePipeline::kClearOnly;

namespace {

bool OptionalStartupCube(const biwa::Sha256Digest& shader, unsigned slot,
                         std::span<const biwa::graphics::MaxwellUniformWord> words,
                         std::span<const std::uint32_t> values) {
    // The startup probe blend dispatch has no cube inputs when its count and
    // all four contributions are zero. Other variants still require bindings.
    constexpr biwa::Sha256Digest blend_shader{
        0xb0, 0xaf, 0xd4, 0x84, 0x98, 0xaa, 0xfd, 0x0d, 0x24, 0xe6, 0x0b, 0x0a, 0xca, 0x6e, 0x95, 0x76,
        0xfe, 0x39, 0xbe, 0xd3, 0xee, 0xd1, 0x3f, 0x5b, 0xee, 0x75, 0x0e, 0x42, 0x43, 0xb3, 0x30, 0x5f,
    };
    if (shader != blend_shader || slot >= 4 || words.size() != 5 || values.size() != words.size()) {
        return false;
    }
    unsigned mask = 0;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const auto& word = words[i];
        if (word.slot != 0 || word.offset >= 20 || word.offset % 4 || values[i] != 0) {
            return false;
        }
        mask |= 1u << (word.offset / 4);
    }
    return mask == 0x1f;
}

}  // namespace

extern "C" BiwaNsoResult biwa_port_nvn_bootstrap(BiwaCpu* cpu, BiwaNsoContext* context) {
    if (auto* nvn = static_cast<biwa::graphics::NvnFrame*>(context->port_data)) {
        nvn->SetOptionalComputeCube(OptionalStartupCube);
    }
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
