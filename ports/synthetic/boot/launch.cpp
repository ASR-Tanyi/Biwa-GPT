// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <format>
#include <iostream>

#include "biwa/core/coverage.h"
#include "biwa/runtime/boot.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

int main(int argc, char** argv) {
    if (argc != 2 && argc != 3) {
        std::cerr << "Usage: biwa-demo-boot <main.nso> [coverage.json]\n";
        return 2;
    }
    try {
        const std::filesystem::path input = argv[1];
        const std::filesystem::path coverage = argc == 3 ? argv[2] : "";
        if (argc == 3 && (coverage.empty() ||
                          (std::filesystem::exists(coverage) && std::filesystem::equivalent(input, coverage)))) {
            std::cerr << "The coverage output must differ from the input NSO\n";
            return 2;
        }
        const auto report = biwa::runtime::BootNso(input, biwa_nso_program);
        if (!report) {
            std::cerr << report.error() << '\n';
            return 1;
        }
        if (argc == 3) {
            const auto saved = biwa::WriteCoverage(coverage, biwa_nso_program.build_id, biwa_nso_program.sha256,
                                                   report->coverage);
            if (!saved) {
                std::cerr << saved.error() << '\n';
                return 1;
            }
        }
        const auto pc = report->cpu.pc;
        if (report->result == BIWA_NSO_SUPERVISOR_CALL) {
            if (report->svc == biwa::runtime::kSvcExitProcess) {
                std::cout << std::format("ExitProcess x0={} interpreted={}\n", report->cpu.x[0],
                                         report->interpreted_instructions);
                return 0;
            }
            std::cerr << std::format("Unhandled SVC {:#x} at guest PC {:#x}\n", report->svc, pc - 4);
        } else if (report->result == BIWA_NSO_MEMORY_FAULT) {
            std::cerr << std::format("Memory fault at {:#x} from guest PC {:#x}\n", report->fault_address, pc);
        } else {
            std::cerr << std::format("Biwa stopped with result {} at guest PC {:#x}\n",
                                     static_cast<int>(report->result), pc);
        }
    } catch (const std::exception& error) {
        std::cerr << "biwa-demo-boot: " << error.what() << '\n';
    }
    return 1;
}
