// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/game/launch.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/core/executable.h"
#include "biwa/core/hex.h"
#include "biwa/core/workspace.h"
#include "biwa/graphics/nvn.h"
#include "biwa/nx/romfs_capture.h"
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
constexpr std::uint64_t kMiB = 1024 * 1024;

struct LaunchOptions {
    FrameMode mode = kDefaultMode;
    bool fastmem = false;
    bool strict_ipc = false;
    bool stats = false;
    bool ephemeral_save = false;
    std::filesystem::path trace;
    std::filesystem::path dump_frames, dump_audio;
    std::filesystem::path input_script, controls;
    std::filesystem::path cache_directory;
    std::filesystem::path fallback_profile;
    unsigned progress_timeout = 0;
    std::size_t frame_limit = 0;
    std::uint64_t block_limit = 0;
    std::optional<Sha256Digest> stop_hash;
    std::filesystem::path romfs;
    std::filesystem::path capture_romfs;
    std::filesystem::path shared_fonts;
    std::filesystem::path save_directory;
    std::vector<std::filesystem::path> replay_romfs;
    std::vector<std::filesystem::path> capture_bases;
    std::vector<std::string_view> include_prefixes;
    std::optional<std::uint64_t> romfs_limit;
};

Sha256Digest CaptureIdentity(const Workspace& workspace) {
    Sha256 hash;
    hash.Update(std::as_bytes(std::span(&workspace.title_id, 1)));
    hash.Update(std::as_bytes(std::span(workspace.revision.c_str(), workspace.revision.size() + 1)));
    for (const auto& module : workspace.modules) {
        hash.Update(std::as_bytes(std::span(module.name.c_str(), module.name.size() + 1)));
        hash.Update(std::as_bytes(std::span(module.build_id)));
        hash.Update(std::as_bytes(std::span(module.sha256)));
    }
    return hash.Finish();
}

bool SameFile(const std::filesystem::path& first, const std::filesystem::path& second) {
    if (first.empty() || second.empty()) {
        return false;
    }
    std::error_code error;
    return std::filesystem::equivalent(first, second, error) ||
           std::filesystem::weakly_canonical(first) == std::filesystem::weakly_canonical(second);
}

Result<nx::StoragePtr> OpenRomfs(const std::filesystem::path& data, const Workspace& workspace,
                                 const LaunchOptions& launch) {
    const auto bundled = workspace.romfs ? data / "romfs.bin" : std::filesystem::path{};
    const auto& image = launch.romfs.empty() ? bundled : launch.romfs;
    const auto aliases_trace = [&](const auto& path) { return SameFile(launch.trace, path); };
    if (aliases_trace(launch.controls) || SameFile(launch.capture_romfs, launch.controls))
        return Fail(Errc::kInvalidArgument, "Use separate paths for controls, trace and capture");
    if (aliases_trace(launch.input_script) || SameFile(launch.capture_romfs, launch.input_script)) {
        return Fail(Errc::kInvalidArgument, "Use separate paths for the input script, trace and capture");
    }
    if (aliases_trace(image) || aliases_trace(bundled) || aliases_trace(launch.capture_romfs) ||
        std::ranges::any_of(launch.replay_romfs, aliases_trace) ||
        std::ranges::any_of(launch.capture_bases, aliases_trace)) {
        return Fail(Errc::kInvalidArgument, "The trace must use a separate path from the RomFS image or capture");
    }
    if (image.empty() && launch.replay_romfs.empty()) {
        if (!launch.capture_romfs.empty()) {
            return Fail(Errc::kInvalidArgument, "--capture-romfs needs an image from --romfs or the workspace");
        }
        return nx::StoragePtr{};
    }
    const auto limit = launch.romfs_limit.value_or(nx::kRomfsCaptureLimit);
    auto storage = launch.replay_romfs.empty() ? nx::OpenFileStorage(image)
                                               : nx::ReplayRomfs(launch.replay_romfs, CaptureIdentity(workspace), limit);
    if (!storage) {
        return std::unexpected(std::move(storage).error());
    }
    if (workspace.romfs && (*storage)->Size() != workspace.romfs->size) {
        return Fail(Errc::kCorrupt, "romfs.bin size does not match the data manifest");
    }
    if (!launch.capture_romfs.empty()) {
        nx::RomfsCaptureSummary summary;
        auto capture = nx::CaptureRomfs(std::move(*storage), launch.capture_romfs, CaptureIdentity(workspace),
                                        limit, launch.include_prefixes, &summary, launch.capture_bases);
        if (capture && !launch.include_prefixes.empty()) {
            std::cerr << std::format("RomFS pre-pack included {} files ({} file bytes). "
                                     "Capture starts at {} of {} bytes ({:.2f} MiB).\n",
                                     summary.files, summary.file_bytes, summary.packed_bytes, limit,
                                     static_cast<double>(summary.packed_bytes) / kMiB) << std::flush;
        }
        return capture;
    }
    return storage;
}

int Launch(const std::filesystem::path& data, const LaunchOptions& launch) {
    const auto workspace = ReadWorkspace(data);
    if (!workspace) {
        std::cerr << workspace.error() << '\n';
        return 1;
    }
    if (workspace->manifest_sha256 != kGameManifest || workspace->modules.size() != kGamePrograms.size()) {
        std::cerr << "The data manifest does not match this game build\n";
        return 1;
    }
    auto romfs = OpenRomfs(data, *workspace, launch);
    if (!romfs) {
        std::cerr << romfs.error() << '\n';
        return 1;
    }
    runtime::BootOptions options;
    // The player does not consume the complete set of interpreted branch targets.
    options.dump_audio = launch.dump_audio;
    options.audio_playback = launch.mode == FrameMode::kWindow;
    options.collect_coverage = false;
    options.contiguous_modules = true;
    options.identity.thread_handle = runtime::kMainThreadHandle;
    ConfigurePortBoot(options);
    options.fastmem = launch.fastmem || options.fastmem;
    if (launch.block_limit) options.max_blocks = launch.block_limit;
    options.base = kImageBase;
    options.identity.program_id = workspace->title_id;
    options.romfs_storage = std::move(*romfs);
    options.shared_fonts_directory = launch.shared_fonts.empty() ? data / "fonts" : launch.shared_fonts;
    options.ephemeral_save = launch.ephemeral_save;
    options.save_directory = launch.save_directory.empty() ? data.parent_path() / "save" : launch.save_directory;
    options.debug_output = &std::cerr;
    options.diagnostic_output = &std::cerr;
    options.strict_ipc = launch.strict_ipc || options.strict_ipc;
    std::ofstream trace;
    if (!launch.trace.empty()) {
        trace.open(launch.trace, std::ios::binary);
        if (!trace) {
            std::cerr << std::format("Could not open trace file {}\n", launch.trace.string());
            return 1;
        }
        options.trace_output = &trace;
    }
    std::vector<graphics::ScriptedInput> script;
    if (!launch.input_script.empty()) {
        std::ifstream input(launch.input_script);
        auto parsed = graphics::ReadInputScript(input);
        if (!parsed) {
            std::cerr << launch.input_script << ": " << parsed.error() << '\n';
            return 1;
        }
        script = std::move(*parsed);
    }
    std::ofstream profile;
    if (!launch.fallback_profile.empty()) {
        profile.open(launch.fallback_profile, std::ios::noreplace);
        if (!profile) {
            std::cerr << "Need a new file for --profile-fallback\n";
            return 1;
        }
        options.fallback_profile = &profile;
    }
    const auto exefs = data / "exefs";
    std::vector<runtime::BootModule> companions;
    for (std::size_t i = 1; i < workspace->modules.size(); ++i) {
        const auto& name = workspace->modules[i].name;
        companions.push_back({name, exefs / name, 0, kGamePrograms[i]});
    }
    options.companions = companions;
    NvnFrame nvn(launch.mode, kPortPipeline, launch.dump_frames);
    if (!launch.controls.empty()) {
        std::ifstream input(launch.controls);
        const auto config = graphics::ReadInputConfig(input);
        if (!config) {
            std::cerr << launch.controls << ": " << config.error() << '\n';
            return 1;
        }
        nvn.SetInputConfig(*config);
    }
    if (launch.stats) nvn.EnableStats(std::cerr);
    if (launch.progress_timeout || launch.stats) {
        options.frame_counter = &nvn.frame_counter();
        options.progress_timeout = std::chrono::seconds(launch.progress_timeout ? launch.progress_timeout : 30);
    }
    nvn.SetCacheDirectory(launch.cache_directory);
    nvn.StopOnFrame(launch.stop_hash);
    nvn.SetPlayback(std::move(script), launch.frame_limit);
    if (launch.mode == FrameMode::kWindow) {
        std::stop_source close;
        options.window_close = close.get_token();
        if (const auto opened = nvn.StartWindow(options.fastmem, std::move(close)); !opened) {
            std::cerr << "Opening Vulkan window failed: " << opened.error() << '\n';
            return opened.error().code() == Errc::kNotFound ? 77 : 1;
        }
    }
    options.port_data = &nvn;
    options.thunk_base = UINT64_C(0x7fff100000);
    options.thunks = NvnFrame::Thunks();
    const auto report = runtime::BootNso(exefs / "main", *kGamePrograms.front(), options);
    nvn.WriteSummary();
    if (launch.stats && report) {
        const auto& audio = report->audio;
        const auto state = !options.audio_playback ? "bypassed" : audio.started ? "started" : "unavailable";
        std::cerr << std::format("Stats WASAPI={} callbacks={} max_gap_ms={:.2f} blocks={} underruns={} dropped={}\n",
                                 state, audio.callbacks, audio.max_gap_ms, audio.blocks, audio.underruns,
                                 audio.dropped_blocks);
    }
    if (options.fallback_profile && !profile.flush()) {
        std::cerr << "Could not finish writing the fallback profile\n";
    }
    if (!launch.cache_directory.empty()) {
        const auto stats = nvn.cache_stats();
        std::cerr << std::format("Graphics cache  SPIR-V hits={} misses={} write_errors={} pipeline_loaded={} "
                                 "image_bytes_reused={} buffer_bytes_reused={} image_bytes_hashed={} pipeline_bytes={}\n",
                                 stats.shader_hits, stats.shader_misses, stats.write_errors, stats.pipeline_loaded,
                                 stats.image_bytes_reused, stats.buffer_bytes_reused, stats.image_bytes_hashed,
                                 stats.pipeline_bytes_loaded);
    }
    if (nvn.defaulted_draws()) {
        std::cerr << std::format("NVN disabled vertex defaults  locations={} draws={}\n",
                                 nvn.defaulted_attributes(), nvn.defaulted_draws());
    }
    if (nvn.varying_draws()) {
        std::cerr << std::format("NVN interstage defaults  initialized={} folded={} draws={}\n",
                                 nvn.initialized_varyings(), nvn.folded_varyings(), nvn.varying_draws());
    }
    if (!report) {
        std::cerr << workspace->revision << ": " << report.error() << '\n';
        return 1;
    }
    if (const auto& failure = nvn.failure()) {
        std::cerr << std::format("{}: graphics stop at PC {:#x}: ", workspace->revision, report->cpu.pc)
                  << *failure << std::endl;
        return failure->code() == Errc::kNotFound ? 77 : 1;
    }
    if (report->result == BIWA_NSO_BLOCK_LIMIT && launch.block_limit) {
        std::cerr << std::format("Guest block limit reached at PC {:#x} frames={} interpreted={}\n",
                                 report->cpu.pc, nvn.frames(), report->interpreted_instructions);
        return 1;
    }
    if (launch.stop_hash && (report->result == BIWA_NSO_WINDOW_CLOSED ||
                            (report->result == BIWA_NSO_SUPERVISOR_CALL && report->svc == runtime::kSvcExitProcess))) {
        std::cerr << std::format("Frame target {} frames={} interpreted={}\n",
            nvn.matched_frame() ? "matched" : "missed", nvn.frames(), report->interpreted_instructions);
        return nvn.matched_frame() && !profile.fail() ? 0 : 1;
    }
    if (report->result == BIWA_NSO_WINDOW_CLOSED) {
        if (launch.frame_limit && nvn.frames() == launch.frame_limit) {
            std::cout << std::format("Frame limit reached frames={} interpreted={}\n", nvn.frames(), report->interpreted_instructions);
        } else {
            std::cout << std::format("Window closed after {} frames\n", nvn.frames());
        }
        return profile.fail() ? 1 : 0;
    }
    if (report->result != BIWA_NSO_SUPERVISOR_CALL || report->svc != runtime::kSvcExitProcess) {
        if (report->result == BIWA_NSO_OK || report->result == BIWA_NSO_THREAD_EXIT) {
            std::cerr << std::format("{}: guest execution ended before ExitProcess at PC {:#x}\n",
                                     workspace->revision, report->cpu.pc);
        }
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
    if (launch.mode == FrameMode::kWindow) {
        nvn.WaitForClose();
    }
    return profile.fail() ? 1 : 0;
}

}  // namespace
}  // namespace biwa::game

int main(int argc, char** argv) {
    // Keep progress and stops visible even when redirected to a hardware-run log.
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;
    try {
        biwa::game::LaunchOptions options;
        bool offscreen = false;
        const auto usage = [&] {
            std::cerr << "Usage: " << argv[0] << " [--offscreen] [--stats] [--progress-timeout <seconds>] [--fastmem] [--trace <file>] [--strict-ipc]\n"
                      << "       [--dump-audio <new.wav>] [--dump-frames <directory>] [--input-script <file>] [--controls <file>] [--frame-limit <n>] [--block-limit <n>] [--stop-on-frame <ppm-sha256>] [--profile-fallback <new-file>]\n"
                      << "       [--cache-dir <directory>] [--shared-fonts <directory>] [--save-dir <directory> | --ephemeral-save]\n"
                      << "       [ [--romfs <file>] [--capture-romfs <file> [--capture-base <file>]...\n"
                      << "                            [--include-prefix <RomFS path>]...]\n"
                      << "         | [--replay-romfs <file>]... ] [--romfs-limit-mib <MiB>]\n";
            return 2;
        };
        const std::pair<std::string_view, std::filesystem::path*> paths[] = {
            {"--trace", &options.trace}, {"--romfs", &options.romfs}, {"--capture-romfs", &options.capture_romfs},
            {"--shared-fonts", &options.shared_fonts}, {"--dump-frames", &options.dump_frames},
            {"--dump-audio", &options.dump_audio}, {"--controls", &options.controls},
            {"--save-dir", &options.save_directory}, {"--input-script", &options.input_script},
            {"--profile-fallback", &options.fallback_profile}, {"--cache-dir", &options.cache_directory},
        };
        for (int i = 1; i < argc; ++i) {
            const std::string_view option = argv[i];
            if (option == "--offscreen" && !offscreen) {
                offscreen = true;
                options.mode = biwa::graphics::FrameMode::kOffscreen;
            } else if (option == "--stop-on-frame" && !options.stop_hash && i + 1 < argc) {
                const auto hash = biwa::ParseHex(argv[++i]);
                if (!hash || hash->size() != biwa::Sha256Digest{}.size()) return usage();
                std::ranges::copy(*hash, options.stop_hash.emplace().begin());
            } else if ((option == "--frame-limit" || option == "--block-limit" || option == "--progress-timeout") && i + 1 < argc) {
                const std::string_view value = argv[++i];
                const auto parse_limit = [&](auto& limit) {
                    if (limit) return false;
                    const auto end = value.data() + value.size();
                    const auto [ptr, ec] = std::from_chars(value.data(), end, limit);
                    return ec == std::errc{} && ptr == end && limit != 0;
                };
                if (!(option == "--progress-timeout" ? parse_limit(options.progress_timeout)
                      : option == "--frame-limit" ? parse_limit(options.frame_limit) : parse_limit(options.block_limit))) {
                    return usage();
                }
            } else if (option == "--stats" && !options.stats) {
                options.stats = true;
            } else if (option == "--fastmem" && !options.fastmem) {
                options.fastmem = true;
            } else if (option == "--strict-ipc" && !options.strict_ipc) {
                options.strict_ipc = true;
            } else if (option == "--ephemeral-save" && !options.ephemeral_save) {
                options.ephemeral_save = true;
            } else if (option == "--include-prefix") {
                if (i + 1 == argc || argv[i + 1][0] == '\0' || std::string_view(argv[i + 1]).starts_with("--")) {
                    std::cerr << "--include-prefix needs a RomFS path such as region_common/shader/\n";
                    return usage();
                }
                options.include_prefixes.emplace_back(argv[++i]);
            } else if (option == "--replay-romfs" || option == "--capture-base") {
                if (i + 1 == argc || argv[i + 1][0] == '\0' || std::string_view(argv[i + 1]).starts_with("--")) {
                    return usage();
                }
                auto& layers = option == "--replay-romfs" ? options.replay_romfs : options.capture_bases;
                layers.emplace_back(argv[++i]);
            } else if (option == "--romfs-limit-mib" && !options.romfs_limit && i + 1 < argc) {
                const std::string_view value = argv[++i];
                std::uint64_t mib = 0;
                const auto end = value.data() + value.size();
                const auto [ptr, ec] = std::from_chars(value.data(), end, mib);
                if (ec != std::errc{} || ptr != end || mib == 0 ||
                    mib > std::numeric_limits<std::uint64_t>::max() / biwa::game::kMiB) {
                    return usage();
                }
                options.romfs_limit = mib * biwa::game::kMiB;
            } else {
                const auto path = std::ranges::find(paths, option, [](const auto& item) { return item.first; });
                if (path == std::end(paths) || !path->second->empty() || i + 1 == argc || argv[i + 1][0] == '\0' ||
                    std::string_view(argv[i + 1]).starts_with("--")) {
                    return usage();
                }
                *path->second = std::filesystem::path(argv[++i]);
            }
        }
        if (options.stop_hash && options.dump_frames.empty()) return usage();
        if (!options.replay_romfs.empty() && (!options.romfs.empty() || !options.capture_romfs.empty())) {
            return usage();
        }
        if (options.ephemeral_save && !options.save_directory.empty()) {
            return usage();
        }
        if ((!options.include_prefixes.empty() || !options.capture_bases.empty()) && options.capture_romfs.empty()) {
            return usage();
        }
        if (options.romfs_limit && options.capture_romfs.empty() && options.replay_romfs.empty()) {
            return usage();
        }
        const auto exe = biwa::ExecutablePath();
        if (!exe) {
            std::cerr << exe.error() << '\n';
            return 1;
        }
        return biwa::game::Launch(exe->parent_path() / "data", options);
    } catch (const std::exception& error) {
        std::cerr << "Biwa: " << error.what() << '\n';
        return 1;
    }
}
