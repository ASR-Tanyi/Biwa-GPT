// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <format>
#include <iostream>
#include <string_view>

#include "biwa/graphics/nvn.h"
#include "biwa/runtime/boot.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

using biwa::graphics::FrameMode;
using biwa::graphics::NvnFrame;

#ifdef _WIN32
constexpr auto kDefaultMode = FrameMode::kWindow;
#else
constexpr auto kDefaultMode = FrameMode::kOffscreen;
#endif

}  // namespace

extern "C" BiwaNsoResult biwa_port_nvn_bootstrap(BiwaCpu* cpu, BiwaNsoContext* context) {
    return NvnFrame::Bootstrap(cpu, context);
}

int main(int argc, char** argv) {
    if ((argc != 2 && argc != 3) || (argc == 3 && std::string_view(argv[2]) != "--offscreen")) {
        std::cerr << "Usage: biwa-demo-frame <frame-main.nso> [--offscreen]\n";
        return 2;
    }
    try {
        const auto mode = argc == 3 ? FrameMode::kOffscreen : kDefaultMode;
        biwa::runtime::BootOptions options;
        NvnFrame port(mode, {
            .device = options.base + 0x1100, .queue = options.base + 0x1108, .window = options.base + 0x1110,
            .command_buffer = options.base + 0x1118, .texture = options.base + 0x1120,
        });
        options.port_data = &port;
        options.thunk_base = UINT64_C(0x7fff100000);
        options.thunks = NvnFrame::Thunks();
        const auto report = biwa::runtime::BootNso(std::filesystem::path(argv[1]), biwa_nso_program, options);
        if (!report) {
            std::cerr << report.error() << '\n';
            return 1;
        }
        if (const auto& failure = port.failure()) {
            std::cerr << std::format("NVN stopped at guest PC {:#x} (LR {:#x}): ", report->cpu.pc, report->cpu.x[30])
                      << *failure << '\n';
            return failure->code() == biwa::Errc::kNotFound ? 77 : 1;
        }
        if (report->result == BIWA_NSO_MEMORY_FAULT) {
            std::cerr << std::format("Memory fault at {:#x} from guest PC {:#x} (LR {:#x})\n",
                                     report->fault_address, report->cpu.pc, report->cpu.x[30]);
            return 1;
        }
        if (report->result != BIWA_NSO_SUPERVISOR_CALL || report->svc != biwa::runtime::kSvcExitProcess ||
            port.frames() != 1 || !report->coverage.empty()) {
            std::cerr << std::format("Biwa stopped with result {} and SVC {:#x} at guest PC {:#x}; frames={}\n",
                                     static_cast<int>(report->result), report->svc, report->cpu.pc, port.frames());
            return 1;
        }
        if (const auto& pixel = port.pixel()) {
            std::cout << std::format("ExitProcess frames=1 rgba={},{},{},{}\n",
                                     (*pixel)[0], (*pixel)[1], (*pixel)[2], (*pixel)[3]);
        } else {
            std::cout << "ExitProcess frames=1 presented=1" << std::endl;
            port.WaitForClose();
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "biwa-demo-frame: " << error.what() << '\n';
    }
    return 1;
}
