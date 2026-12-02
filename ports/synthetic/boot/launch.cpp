// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <filesystem>
#include <format>
#include <iostream>
#include <string_view>

#include "biwa/core/coverage.h"
#include "biwa/runtime/boot.h"

extern "C" const BiwaNsoProgram biwa_nso_program;
extern "C" const BiwaNsoProgram biwa_nso_program_peer;

namespace {

BiwaNsoResult Tick(BiwaCpu* cpu, BiwaNsoContext*) {
    cpu->x[9] = 1;
    return BIWA_NSO_OK;
}

constexpr std::array<BiwaGuestThunk, 1> kThunks{Tick};
constexpr std::array kImports{biwa::runtime::BootImport{"biwa_fixture_tick", 0}};

}  // namespace

int main(int argc, char** argv) {
    const bool link_peer = argc == 4 && std::string_view(argv[2]) == "--peer";
    if (argc != 2 && argc != 3 && !link_peer) {
        std::cerr << "Usage: biwa-demo-boot <main.nso> [coverage.json | --peer <peer.nso>]\n";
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
        biwa::runtime::BootOptions options;
        std::array<biwa::runtime::BootModule, 1> companions{};
        if (link_peer) {
            companions[0] = {"peer", argv[3], UINT64_C(0x7200000000), &biwa_nso_program_peer};
            options.companions = companions;
            options.romfs_image = input;
        } else {
            options.thunk_base = UINT64_C(0x7fff100000);
            options.thunks = kThunks;
            options.imports = kImports;
        }
        const auto report = biwa::runtime::BootNso(input, biwa_nso_program, options);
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
                if (report->cpu.x[9] != 1) {
                    std::cerr << "The guest did not call its imported function\n";
                    return 1;
                }
                if (report->cpu.x[10] != 1 || report->cpu.x[12] != 0) {
                    std::cerr << "The exclusive increment did not update its guest counter\n";
                    return 1;
                }
                const auto expected_initializers = link_peer ? 4u : 1u;
                if (report->initializers_completed != expected_initializers ||
                    report->cpu.x[17] != (link_peer ? 42u : 32u) || report->cpu.x[8] != 0) {
                    std::cerr << "Unexpected initializer state at main entry\n";
                    return 1;
                }
                if (report->cpu.x[18] != 0x5a || report->cpu.x[20] != 1 ||
                    (link_peer && (report->cpu.x[21] != 1 || report->cpu.x[22] != 0x5a || report->cpu.x[24] != 0xe401))) {
                    std::cerr << "Unexpected guest thread region or Horizon identity results\n";
                    return 1;
                }
                if (report->cpu.x[23] != options.heap_capacity || report->cpu.x[27] != options.heap_base ||
                    (link_peer && (report->cpu.x[28] != 0x200000 || report->cpu.x[29] != 5))) {
                    std::cerr << "Unexpected heap mapping reported by the guest\n";
                    return 1;
                }
                if (link_peer && report->cpu.x[2] != 0x07060504) {
                    std::cerr << "The guest did not read the fixture bytes from its RomFS storage\n";
                    return 1;
                }
                constexpr auto english_us = UINT64_C(0x53552d6e65);
                if (link_peer && (report->cpu.x[19] != english_us || report->cpu.x[4] != english_us)) {
                    std::cerr << "The guest did not read the default language and language list from set\n";
                    return 1;
                }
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
