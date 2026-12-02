// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/game/launch.h"
#include "biwa/graphics/nvn.h"

const biwa::graphics::FramePipeline biwa::game::kPortPipeline = biwa::graphics::FramePipeline::kPositionColor;

extern "C" BiwaNsoResult biwa_port_nvn_bootstrap(BiwaCpu* cpu, BiwaNsoContext* context) {
    return biwa::graphics::NvnFrame::Bootstrap(cpu, context);
}
