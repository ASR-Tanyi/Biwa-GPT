// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <filesystem>
#include <format>
#include <iostream>
#include <optional>
#include <string_view>
#include <utility>

#include "biwa/graphics/frame.h"
#include "biwa/runtime/boot.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

using biwa::graphics::FrameMode;
using biwa::graphics::Rgba8;
using biwa::graphics::VulkanFrame;

#ifdef _WIN32
constexpr auto kDefaultMode = FrameMode::kWindow;
#else
constexpr auto kDefaultMode = FrameMode::kOffscreen;
#endif

struct PortState {
    FrameMode mode;
    std::optional<VulkanFrame> target;
    std::optional<biwa::Error> failure;
    std::optional<Rgba8> pixel;
    std::size_t frames = 0;
};

}  // namespace

extern "C" BiwaNsoResult biwa_port_clear_frame(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto* port = static_cast<PortState*>(context->port_data);
    if (!port) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    if (!port->target) {
        auto created = VulkanFrame::Create(port->mode);
        if (!created) {
            port->failure = std::move(created).error();
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        port->target.emplace(std::move(*created));
    }

    const auto packed = static_cast<std::uint32_t>(cpu->x[0]);
    Rgba8 color{};
    for (std::size_t i = 0; i < color.size(); ++i) {
        color[i] = static_cast<std::uint8_t>(packed >> (8 * i));
    }
    const auto result = port->target->Clear(color);
    if (!result) {
        port->failure = result.error();
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    port->pixel = *result;
    ++port->frames;
    return BIWA_NSO_OK;
}

int main(int argc, char** argv) {
    if ((argc != 2 && argc != 3) || (argc == 3 && std::string_view(argv[2]) != "--offscreen")) {
        std::cerr << "Usage: biwa-demo-frame <frame-main.nso> [--offscreen]\n";
        return 2;
    }
    try {
        PortState port{
            .mode = argc == 3 ? FrameMode::kOffscreen : kDefaultMode,
            .target = {}, .failure = {}, .pixel = {},
        };
        const auto report = biwa::runtime::BootNso(std::filesystem::path(argv[1]), biwa_nso_program,
                                                   {.port_data = &port});
        if (!report) {
            std::cerr << report.error() << '\n';
            return 1;
        }
        if (port.failure) {
            std::cerr << std::format("graphics takeover stopped at guest PC {:#x}: ", report->cpu.pc)
                      << *port.failure << '\n';
            return port.failure->code() == biwa::Errc::kNotFound ? 77 : 1;
        }
        if (report->result != BIWA_NSO_SUPERVISOR_CALL || report->svc != biwa::runtime::kSvcExitProcess ||
            port.frames != 1 || !port.target) {
            std::cerr << std::format("Biwa stopped with result {} and SVC {:#x} at guest PC {:#x}; frames={}\n",
                                     static_cast<int>(report->result), report->svc, report->cpu.pc, port.frames);
            return 1;
        }
        if (port.pixel) {
            const auto& pixel = *port.pixel;
            std::cout << std::format("ExitProcess frames=1 rgba={},{},{},{}\n", pixel[0], pixel[1], pixel[2], pixel[3]);
        } else {
            std::cout << "ExitProcess frames=1 presented=1" << std::endl;
            port.target->WaitForClose();
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "biwa-demo-frame: " << error.what() << '\n';
        return 1;
    }
}
