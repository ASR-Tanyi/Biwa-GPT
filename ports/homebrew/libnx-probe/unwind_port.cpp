// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <cstdio>

#include "biwa/game/launch.h"

namespace biwa::game {

const graphics::FramePipeline kPortPipeline = graphics::FramePipeline::kClearOnly;

}  // namespace biwa::game

extern "C" BiwaNsoResult biwa_port_check_stack(BiwaCpu* cpu, BiwaNsoContext*) {
    static thread_local std::array<std::uintptr_t, 2> first{};
    std::uint8_t marker{};
    const auto address = reinterpret_cast<std::uintptr_t>(&marker);
    const auto group = cpu->x[0];
    if (group >= first.size()) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    auto& expected = first[group];
    if (expected == 0) {
        expected = address;
    }
    if (address != expected) {
        std::fputs("Biwa libnx unwind changed the host stack at a repeated checkpoint\n", stderr);
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    return BIWA_NSO_OK;
}
