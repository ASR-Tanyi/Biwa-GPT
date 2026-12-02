// SPDX-License-Identifier: GPL-3.0-or-later

#include "commands.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "biwa/core/executable.h"
#include "biwa/core/file.h"
#include "biwa/core/hex.h"
#include "biwa/core/json.h"
#include "biwa/core/workspace.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

namespace biwa::tools {
namespace {

namespace fs = std::filesystem;

struct BuildPaths {
    fs::path port;
    fs::path workspace;
    fs::path output;
};

BuildPaths ParseBuildPaths(std::span<char* const> arguments) {
    BuildPaths paths;
    for (std::size_t i = 0; i < arguments.size(); i += 2) {
        const std::string_view flag = arguments[i];
        auto* path = flag == "--port" ? &paths.port : flag == "--workspace" ? &paths.workspace :
                     flag == "--out" ? &paths.output : nullptr;
        if (!path || !path->empty() || i + 1 >= arguments.size() || arguments[i + 1][0] == '\0') {
            throw std::runtime_error(std::format("unknown, repeated, or missing value for '{}'", flag));
        }
        *path = arguments[i + 1];
    }
    if (paths.port.empty() || paths.workspace.empty() || paths.output.empty()) {
        throw std::runtime_error("usage: biwa build --port <directory> --workspace <directory> --out <directory>");
    }
    return paths;
}

const lift::PortModules& SelectRevision(const lift::PortProfile& profile, Workspace& workspace) {
    if (profile.title_id != workspace.title_id) {
        throw std::runtime_error(std::format("workspace title {:016x} does not match the port title {:016x}",
                                             workspace.title_id, profile.title_id));
    }
    const std::string* version = nullptr;
    const lift::PortModules* selected = nullptr;
    std::string supported;
    for (const auto& [name, modules] : profile.revisions) {
        if (!supported.empty()) {
            supported += ", ";
        }
        supported += name;
        if ((!workspace.revision.empty() && workspace.revision != name) || modules.size() != workspace.modules.size()) {
            continue;
        }
        const bool matches = std::ranges::all_of(workspace.modules, [&](const auto& module) {
            const auto pin = modules.find(module.name);
            return pin != modules.end() && pin->second.build_id == module.build_id && pin->second.sha256 == module.sha256;
        });
        if (matches) {
            if (selected) {
                throw std::runtime_error(std::format("workspace matches both '{}' and '{}'. Specify its revision.",
                                                     *version, name));
            }
            version = &name;
            selected = &modules;
        }
    }
    if (!selected) {
        throw std::runtime_error(std::format("workspace modules do not match a supported revision (supported: {})", supported));
    }
    workspace.revision = *version;
    return *selected;
}

class BuildLock {
   public:
    explicit BuildLock(const fs::path& path) {
#ifdef _WIN32
        handle_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            ThrowError(path, static_cast<int>(GetLastError()));
        }
#else
        handle_ = open(path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0666);
        if (handle_ < 0) {
            ThrowError(path, errno);
        }
        if (flock(handle_, LOCK_EX | LOCK_NB) != 0) {
            const auto error = errno;
            close(handle_);
            ThrowError(path, error);
        }
#endif
    }
    BuildLock(const BuildLock&) = delete;
    BuildLock& operator=(const BuildLock&) = delete;
    ~BuildLock() {
#ifdef _WIN32
        CloseHandle(handle_);
#else
        close(handle_);
#endif
    }

   private:
    [[noreturn]] static void ThrowError(const fs::path& path, int error) {
        throw fs::filesystem_error("cannot lock the build directory", path, {error, std::system_category()});
    }

#ifdef _WIN32
    HANDLE handle_;
#else
    int handle_;
#endif
};

std::string FileStamp(const fs::path& path) {
    return Checked(Checked(InputFile::Open(path)).Stamp());
}

void WriteTextIfChanged(const fs::path& path, const std::string& text) {
    const auto previous = ReadFileText(path);
    if (!previous || *previous != text) {
        Checked(WriteFileAtomic(path, std::as_bytes(std::span(text))));
    }
}

void VerifyPreparedFile(const fs::path& source, const Sha256Digest& digest, std::optional<std::uint64_t> size,
                        std::string_view name, Json& receipt, const fs::path& destination = {}) {
    const auto input = Checked(InputFile::Open(source));
    if (size && input.Size() != *size) {
        throw std::runtime_error(std::format("{} size does not match the workspace manifest", name));
    }
    const auto stamp = Checked(input.Stamp());
    const auto identity = ToHex(digest) + " " + stamp;
    if (destination.empty() && receipt == identity) {
        return;
    }
    std::optional<OutputFile> output;
    if (!destination.empty()) {
        output = Checked(OutputFile::Create(destination));
    }

    std::cout << std::format("{} {}\n", output ? "Copying" : "Verifying", name);
    Sha256 hash;
    std::vector<std::byte> buffer(static_cast<std::size_t>(std::min<std::uint64_t>(1024 * 1024, input.Size())));
    for (std::uint64_t offset = 0; offset < input.Size();) {
        const auto length = std::min<std::uint64_t>(buffer.size(), input.Size() - offset);
        const auto chunk = std::span(buffer).first(static_cast<std::size_t>(length));
        Checked(input.ReadAt(offset, chunk));
        hash.Update(chunk);
        if (output) {
            Checked(output->WriteAt(offset, chunk));
        }
        offset += length;
    }
    if (Checked(input.Stamp()) != stamp) {
        throw std::runtime_error(std::format("{} changed during verification", name));
    }
    if (hash.Finish() != digest) {
        throw std::runtime_error(std::format("{} SHA-256 mismatch", name));
    }
    if (output) {
        Checked(output->Close());
    }
    receipt = identity;
}

Workspace PrepareGameData(const fs::path& source, const Workspace& workspace, const fs::path& product,
                          bool installed, Json& receipts) {
    const auto data = product / "data";
    auto previous = ReadWorkspace(data);
    const bool same_data = previous && previous->title_id == workspace.title_id &&
                           previous->revision == workspace.revision && previous->modules == workspace.modules &&
                           previous->romfs == workspace.romfs;
    if (installed && !same_data) {
        throw std::runtime_error("the output folder has different prepared data. Choose a new --out directory.");
    }
    if (!same_data) {
        // Only the unpublished product in the build directory is replaceable here.
        fs::remove_all(product);
        fs::create_directories(data / "exefs");
    }
    const auto prepare = [&](const std::string& relative, const Sha256Digest& digest,
                             std::optional<std::uint64_t> size, std::string_view name) {
        const auto target = data / relative;
        VerifyPreparedFile(source / relative, digest, size, name, receipts["source/" + relative],
                           same_data ? fs::path{} : target);
        auto& staged = receipts["data/" + relative];
        if (same_data) {
            VerifyPreparedFile(target, digest, size, name, staged);
        } else {
            staged = ToHex(digest) + " " + FileStamp(target);
        }
    };
    for (const auto& module : workspace.modules) {
        prepare("exefs/" + module.name, module.sha256, std::nullopt, module.name + " NSO");
    }
    if (const auto& romfs = workspace.romfs) {
        prepare("romfs.bin", romfs->sha256, romfs->size, "romfs.bin");
    }
    if (!same_data) {
        Checked(WriteWorkspace(data, workspace));
        return Checked(ReadWorkspace(data));
    }
    std::cout << "Reusing prepared game data\n";
    return *std::move(previous);
}

std::string LiftKey(const lift::PortRevision& port, const std::string& lifter_digest) {
    const auto bindings = [](const auto& list) {
        auto encoded = Json::array();
        for (const auto& [offset, binding] : list) {
            encoded.push_back({offset, binding.callback, binding.with_context});
        }
        return encoded;
    };
    const Json entry = port.entry ? Json(*port.entry) : Json(nullptr);
    const auto key = Json::array({lifter_digest, port.module, ToHex(port.build_id), ToHex(port.sha256), entry,
                                  port.entries, bindings(port.hooks), bindings(port.takeovers)}).dump();
    return ToHex(Sha256Of(std::as_bytes(std::span(key))));
}

void PrepareLiftedModule(const lift::PortRevision& port, const std::string& lifter_digest,
                         const fs::path& input, const fs::path& output, Json& receipt) {
    const auto key = LiftKey(port, lifter_digest);
    if (fs::is_regular_file(output) && receipt == key + " " + FileStamp(output)) {
        std::cout << "Reusing lifted " << port.module << '\n';
        return;
    }
    WriteTextIfChanged(output, LiftModule(port, input));
    receipt = key + " " + FileStamp(output);
}

void GenerateLauncherInputs(const Workspace& workspace, const fs::path& output) {
    std::string source = "/* Generated by Biwa. */\n#include \"biwa/game/launch.h\"\n\n";
    std::string programs;
    for (const auto& module : workspace.modules) {
        const auto symbol = module.name == "main" ? "biwa_nso_program" : "biwa_nso_program_" + module.name;
        source += std::format("extern \"C\" const BiwaNsoProgram {};\n", symbol);
        programs += std::format("    &{},\n", symbol);
    }
    source += "\nnamespace biwa::game {\n\nconst Sha256Digest kGameManifest{\n    ";
    for (const auto byte : workspace.manifest_sha256) {
        source += std::format("0x{:02x}, ", byte);
    }
    source += "\n};\n\n";
    source += "static const BiwaNsoProgram* const programs[]{\n" + programs + "};\n";
    source += "const std::span<const BiwaNsoProgram* const> kGamePrograms = programs;\n\n}  // namespace biwa::game\n";
    WriteTextIfChanged(output, source);
}

#ifdef _WIN32

std::wstring QuoteArgument(std::wstring_view argument) {
    std::wstring quoted(1, L'"');
    std::size_t backslashes = 0;
    for (const auto ch : argument) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        quoted.append(ch == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
        quoted.push_back(ch);
        backslashes = 0;
    }
    quoted.append(2 * backslashes, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

void RunCmake(const std::vector<fs::path>& arguments) {
    std::wstring command = L"cmake.exe";
    for (const auto& argument : arguments) {
        command += L' ';
        command += QuoteArgument(argument.native());
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    // CTest and other parents can redirect the standard handles.
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process)) {
        throw std::runtime_error(std::format("cannot start CMake from PATH (Windows error {})", GetLastError()));
    }
    CloseHandle(process.hThread);
    DWORD exit_code = 0;
    const bool finished = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                          GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hProcess);
    if (!finished || exit_code != 0) {
        throw std::runtime_error(std::format("CMake failed (exit code {})", exit_code));
    }
}

constexpr std::string_view kExeSuffix = ".exe";
#else

void RunCmake(const std::vector<fs::path>& arguments) {
    std::vector<std::string> strings{"cmake"};
    for (const auto& argument : arguments) {
        strings.push_back(argument.native());
    }
    std::vector<char*> argv;
    for (auto& string : strings) {
        argv.push_back(string.data());
    }
    argv.push_back(nullptr);
    pid_t pid;
    if (const auto error = posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(), environ); error != 0) {
        throw std::system_error(error, std::generic_category(), "cannot start CMake from PATH");
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "waiting for CMake");
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw std::runtime_error(WIFEXITED(status) ? std::format("CMake failed (exit code {})", WEXITSTATUS(status)) :
                                                   "CMake terminated before the build completed");
    }
}

constexpr std::string_view kExeSuffix;
#endif

void ConfigureBuild(const fs::path& sdk, const fs::path& build, const fs::path& generated,
                    const fs::path& port, const Workspace& workspace, Json& saved_configuration) {
    const auto text = [](const auto& path) {
        const auto utf8 = path.u8string();
        return std::string(utf8.begin(), utf8.end());
    };
    auto settings = text(sdk);
    settings.push_back('\0');
    settings += text(build);
    for (const auto* name : {"CC", "CXX", "CFLAGS", "CXXFLAGS", "LDFLAGS", "CMAKE_TOOLCHAIN_FILE", "PATH"}) {
        settings.push_back('\0');
        if (const auto* value = std::getenv(name)) {
            settings += value;
        }
    }
    const auto key = ToHex(Sha256Of(std::as_bytes(std::span(settings))));
    auto generated_arg = fs::path("-DBIWA_GENERATED:PATH=");
    auto port_arg = fs::path("-DBIWA_PORT:PATH=");
    generated_arg += generated;
    port_arg += port;
    std::string modules_arg = "-DBIWA_MODULES:STRING=" + workspace.modules.front().name;
    for (const auto& module : std::span(workspace.modules).subspan(1)) {
        modules_arg += ";" + module.name;
    }
    std::vector<fs::path> arguments{
        "-S", sdk, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", generated_arg, port_arg, modules_arg,
    };
    if (saved_configuration != key && fs::exists(build / "CMakeCache.txt")) {
        arguments.push_back("--fresh");
    }
    std::cout << std::flush;
    RunCmake(arguments);
    saved_configuration = key;
}

void PublishExecutable(const fs::path& native, const fs::path& output, const fs::path& pending,
                       const std::string& name, bool installed, Json& receipt) {
    const auto destination = output / name;
    const auto built_stamp = FileStamp(native);
    if (installed && receipt == Json::array({built_stamp, FileStamp(destination)})) {
        std::cout << "Reusing game executable " << destination << '\n';
        return;
    }
    if (!installed) {
        // Keep only the verified data if a previous publication was interrupted.
        for (const auto& entry : fs::directory_iterator(pending)) {
            if (entry.path().filename() != "data") {
                fs::remove_all(entry.path());
            }
        }
        fs::copy_file(native, pending / name, fs::copy_options::overwrite_existing);
        if (fs::exists(fs::symlink_status(output))) {
            throw std::runtime_error("output appeared during the build at " + output.string());
        }
        fs::rename(pending, output);
    } else {
        auto replacement = pending;
        replacement += ".exe.tmp";
        fs::copy_file(native, replacement, fs::copy_options::overwrite_existing);
        fs::rename(replacement, destination);
    }
    receipt = Json::array({built_stamp, FileStamp(destination)});
    std::cout << "Built " << destination << '\n';
}

}  // namespace

void BuildGame(std::span<char* const> arguments) {
    const auto paths = ParseBuildPaths(arguments);
    const auto output = fs::weakly_canonical(fs::absolute(paths.output));
    const auto port = fs::canonical(paths.port);
    const auto name = port.filename().string();
    if (!IsWorkspaceName(name) || !fs::is_regular_file(port / "port.cpp")) {
        throw std::runtime_error("the port needs a lowercase directory name and a port.cpp file");
    }
    const auto lifter = Checked(ExecutablePath());
    const auto sdk = lifter.parent_path() / "sdk";
    if (!fs::is_regular_file(sdk / "CMakeLists.txt")) {
        throw std::runtime_error("the build kit's sdk directory must be next to the installed Biwa executable");
    }

    auto workspace = Checked(ReadWorkspace(paths.workspace));
    const auto profile = lift::ReadPortProfile(port / "port.json");
    const auto& modules = SelectRevision(profile, workspace);
    const auto exe_name = name + std::string(kExeSuffix);
    auto directory = output;
    directory += ".biwa-build";
    fs::create_directories(directory);
    const BuildLock lock(directory / "lock");
    const bool installed = fs::exists(fs::symlink_status(output));
    if (installed && (!fs::is_directory(output) || !fs::is_regular_file(output / exe_name))) {
        throw std::runtime_error("rebuilding requires an existing play folder for " + exe_name +
                                 ". Choose a new --out directory.");
    }
    const auto stamp_path = directory / "receipts.json";
    auto saved = ReadJson(stamp_path);
    auto receipts = saved && saved->is_object() ? std::move(*saved) : Json::object();
    auto written = receipts;
    const auto save_receipts = [&] {
        if (receipts != written) {
            Checked(WriteJson(stamp_path, receipts));
            written = receipts;
        }
    };

    std::cout << std::format("Building {} revision {}\n", name, workspace.revision) << std::flush;
    const auto pending = directory / "game";
    const auto& product = installed ? output : pending;
    workspace = PrepareGameData(paths.workspace, workspace, product, installed, receipts);
    save_receipts();

    const auto generated = directory / "generated";
    fs::create_directories(generated);
    const auto lifter_digest = ToHex(Sha256Of(Checked(ReadFileBytes(lifter))));
    for (const auto& module : workspace.modules) {
        PrepareLiftedModule(modules.at(module.name), lifter_digest, product / "data" / "exefs" / module.name,
                           generated / (module.name + ".c"), receipts["lift/" + module.name]);
    }
    GenerateLauncherInputs(workspace, generated / "game.cpp");
    save_receipts();

    const auto build = directory / "build";
    ConfigureBuild(sdk, build, generated, port, workspace, receipts["cmake"]);
    save_receipts();
    RunCmake({"--build", build});
    const auto native = build / ("biwa-game" + std::string(kExeSuffix));
    PublishExecutable(native, output, pending, exe_name, installed, receipts["executable"]);
    save_receipts();
}

}  // namespace biwa::tools
