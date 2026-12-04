// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/game/launch.h"

#include <filesystem>
#include <format>
#include <iostream>
#include <string_view>
#include <vector>

#include "biwa/core/executable.h"
#include "biwa/core/file.h"
#include "biwa/core/workspace.h"
#include "biwa/graphics/nvn.h"
#include "biwa/runtime/boot.h"

namespace biwa::game {
namespace {

using graphics::FrameMode;
using graphics::NvnFrame;

#ifdef _WIN32
constexpr auto kDefaultMode = FrameMode::kWindow;
#else
constexpr auto kDefaultMode = FrameMode::kOffscreen;
#endif

// The NSO group starts between the default heap and the stack, TLS and thunk mappings.
constexpr std::uint64_t kImageBase = UINT64_C(0x5000000000);

int Launch(const std::filesystem::path& data, FrameMode mode, bool fastmem) {
    const auto workspace = ReadWorkspace(data);
    if (!workspace) {
        std::cerr << workspace.error() << '\n';
        return 1;
    }
    if (workspace->manifest_sha256 != kGameManifest || workspace->modules.size() != kGamePrograms.size()) {
        std::cerr << "The data manifest does not match this game build\n";
        return 1;
    }
    runtime::BootOptions options;
    options.contiguous_modules = true;
    options.identity.thread_handle = runtime::kMainThreadHandle;
    ConfigurePortBoot(options);
    options.fastmem = fastmem || options.fastmem;
    options.base = kImageBase;
    options.identity.program_id = workspace->title_id;
    options.debug_output = &std::cerr;
    if (workspace->romfs) {
        options.romfs_image = data / "romfs.bin";
        const auto file = InputFile::Open(options.romfs_image);
        if (!file) {
            std::cerr << file.error() << '\n';
            return 1;
        }
        if (file->Size() != workspace->romfs->size) {
            std::cerr << "romfs.bin size does not match the data manifest\n";
            return 1;
        }
    }
    const auto exefs = data / "exefs";
    std::vector<runtime::BootModule> companions;
    for (std::size_t i = 1; i < workspace->modules.size(); ++i) {
        const auto& name = workspace->modules[i].name;
        companions.push_back({name, exefs / name, 0, kGamePrograms[i]});
    }
    options.companions = companions;
    NvnFrame nvn(mode, kPortPipeline);
    options.port_data = &nvn;
    options.thunk_base = UINT64_C(0x7fff100000);
    options.thunks = NvnFrame::Thunks();
    const auto report = runtime::BootNso(exefs / "main", *kGamePrograms.front(), options);
    if (!report) {
        std::cerr << workspace->revision << ": " << report.error() << '\n';
        return 1;
    }
    if (const auto& failure = nvn.failure()) {
        std::cerr << std::format("{}: NVN stopped at guest PC {:#x}: ", workspace->revision, report->cpu.pc)
                  << *failure << '\n';
        return failure->code() == Errc::kNotFound ? 77 : 1;
    }
    if (report->result != BIWA_NSO_SUPERVISOR_CALL || report->svc != runtime::kSvcExitProcess) {
        std::cerr << std::format("{}: Biwa stopped with result {} and SVC {:#x} at guest PC {:#x} (fault {:#x})\n",
                                 workspace->revision, static_cast<int>(report->result), report->svc,
                                 report->cpu.pc, report->fault_address);
        return 1;
    }
    std::cout << std::format("ExitProcess frames={}", nvn.frames());
    if (const auto& pixels = nvn.pixels()) {
        const auto& [center, corner] = *pixels;
        std::cout << std::format(" center={},{},{},{} corner={},{},{},{}", center[0], center[1], center[2], center[3],
                                 corner[0], corner[1], corner[2], corner[3]);
    } else if (nvn.frames() != 0) {
        std::cout << " presented=" << nvn.frames();
    }
    std::cout << std::endl;
    if (mode == FrameMode::kWindow) {
        nvn.WaitForClose();
    }
    return 0;
}

}  // namespace
}  // namespace biwa::game

int main(int argc, char** argv) {
    bool offscreen = false;
    bool fastmem = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--offscreen" && !offscreen) {
            offscreen = true;
        } else if (option == "--fastmem" && !fastmem) {
            fastmem = true;
        } else {
            std::cerr << "Usage: " << argv[0] << " [--offscreen] [--fastmem]\n";
            return 2;
        }
    }
    try {
        const auto exe = biwa::ExecutablePath();
        if (!exe) {
            std::cerr << exe.error() << '\n';
            return 1;
        }
        return biwa::game::Launch(exe->parent_path() / "data",
                                  offscreen ? biwa::graphics::FrameMode::kOffscreen : biwa::game::kDefaultMode,
                                  fastmem);
    } catch (const std::exception& error) {
        std::cerr << "Biwa: " << error.what() << '\n';
        return 1;
    }
}
