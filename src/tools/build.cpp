// SPDX-License-Identifier: GPL-3.0-or-later

#include "commands.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "biwa/core/executable.h"
#include "biwa/core/file.h"
#include "biwa/core/hex.h"
#include "biwa/core/json.h"
#include "biwa/core/workspace.h"
#include "biwa/nx/nso.h"
#include "biwa/nx/nsp.h"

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

struct ImportPaths {
    fs::path nsp;
    fs::path update;
    fs::path keys;
    fs::path output;
};

struct BuildPaths : ImportPaths {
    fs::path port;
    fs::path workspace;
};

struct PreparePaths : ImportPaths {
    fs::path exefs;
    fs::path romfs;
};

void ParsePaths(std::span<char* const> arguments,
                std::initializer_list<std::pair<std::string_view, fs::path*>> options) {
    for (std::size_t i = 0; i < arguments.size(); i += 2) {
        const std::string_view flag = arguments[i];
        const auto option = std::ranges::find_if(options, [&](const auto& item) { return item.first == flag; });
        if (option == options.end() || !option->second->empty() || i + 1 >= arguments.size() ||
            arguments[i + 1][0] == '\0') {
            throw std::runtime_error(std::format("unknown, repeated, or missing value for '{}'", flag));
        }
        *option->second = arguments[i + 1];
    }
}

BuildPaths ParseBuildPaths(std::span<char* const> arguments) {
    BuildPaths paths;
    ParsePaths(arguments, {{"--port", &paths.port}, {"--workspace", &paths.workspace},
                           {"--nsp", &paths.nsp}, {"--update", &paths.update},
                           {"--keys", &paths.keys}, {"--out", &paths.output}});
    if (paths.port.empty() || paths.output.empty() || paths.workspace.empty() == paths.nsp.empty() ||
        (paths.nsp.empty() && (!paths.keys.empty() || !paths.update.empty()))) {
        throw std::runtime_error("usage: biwa build --port <directory> --out <directory> "
                                 "(--workspace <directory> | --nsp <base.nsp> [--update <update.nsp>] [--keys <file>])");
    }
    return paths;
}

PreparePaths ParsePreparePaths(std::span<char* const> arguments) {
    PreparePaths paths;
    ParsePaths(arguments, {{"--nsp", &paths.nsp}, {"--update", &paths.update},
                           {"--keys", &paths.keys}, {"--exefs", &paths.exefs}, {"--romfs", &paths.romfs},
                           {"--out", &paths.output}});
    if (paths.output.empty() || paths.nsp.empty() == paths.exefs.empty() ||
        (!paths.exefs.empty() && (!paths.update.empty() || !paths.keys.empty())) ||
        (!paths.nsp.empty() && !paths.romfs.empty())) {
        throw std::runtime_error("usage: biwa prepare --out <directory> "
                                 "(--nsp <base.nsp> [--update <update.nsp>] [--keys <file>] | "
                                 "--exefs <directory> [--romfs <file>])");
    }
    return paths;
}

fs::path ResolveOutput(const fs::path& path) {
    auto output = fs::weakly_canonical(fs::absolute(path));
    if (!output.has_filename() && output != output.root_path()) {
        output = output.parent_path();
    }
    return output;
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

void WriteTextIfChanged(const fs::path& path, std::string_view text) {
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

bool SameExefs(const Workspace& a, const Workspace& b) {
    return a.title_id == b.title_id && a.revision == b.revision && a.modules == b.modules;
}

bool SameGameData(const Workspace& a, const Workspace& b) {
    return SameExefs(a, b) && a.romfs == b.romfs;
}

template <typename Prepare>
void ForEachWorkspaceFile(const Workspace& workspace, Prepare prepare) {
    for (const auto& module : workspace.modules) {
        prepare("exefs/" + module.name, module.sha256, std::nullopt, module.name + " NSO");
    }
    if (const auto& romfs = workspace.romfs) {
        prepare("romfs.bin", romfs->sha256, romfs->size, "romfs.bin");
    }
}

void ResetStagedGame(const fs::path& product, std::initializer_list<fs::path> inputs) {
    if (fs::exists(product)) {
        for (const auto& input : inputs) {
            if (input.empty()) {
                continue;
            }
            const auto resolved = fs::canonical(input);
            const auto parent = fs::canonical(fs::absolute(input).parent_path());
            for (auto path : {resolved, parent}) {
                while (true) {
                    if (fs::equivalent(path, product)) {
                        throw std::runtime_error("the staged play folder contains a build input. Choose a new --out directory.");
                    }
                    if (path == path.root_path()) {
                        break;
                    }
                    path = path.parent_path();
                }
            }
        }
        fs::remove_all(product);
    }
    fs::create_directories(product / "data" / "exefs");
}

Workspace PrepareGameData(const fs::path& source, const Workspace& workspace, const fs::path& product,
                          bool installed, Json& receipts) {
    const auto data = product / "data";
    auto previous = ReadWorkspace(data);
    const bool same_data = previous && SameGameData(*previous, workspace);
    if ((installed || source == data) && !same_data) {
        throw std::runtime_error("the output folder has different prepared data. Choose a new --out directory.");
    }
    if (!same_data) {
        // Only the unpublished product in the build directory is replaceable here.
        ResetStagedGame(product, {source});
    }
    const auto prepare = [&](const std::string& relative, const Sha256Digest& digest,
                             std::optional<std::uint64_t> size, std::string_view name) {
        const auto target = data / relative;
        if (source != data) {
            VerifyPreparedFile(source / relative, digest, size, name, receipts["source/" + relative],
                               same_data ? fs::path{} : target);
        }
        auto& staged = receipts["data/" + relative];
        if (same_data) {
            VerifyPreparedFile(target, digest, size, name, staged);
        } else {
            staged = ToHex(digest) + " " + FileStamp(target);
        }
    };
    ForEachWorkspaceFile(workspace, prepare);
    if (!same_data) {
        Checked(WriteWorkspace(data, workspace));
        return Checked(ReadWorkspace(data));
    }
    std::cout << "Reusing prepared game data\n";
    return *std::move(previous);
}

Sha256Digest DigestStorage(const nx::Storage& storage, const fs::path& destination) {
    std::optional<OutputFile> output;
    if (!destination.empty()) {
        output = Checked(OutputFile::Create(destination));
    }
    Sha256 hash;
    // One reader keeps the digest in file order while it streams the verified section.
    Checked(nx::ForEachPiece(storage, [&](std::uint64_t offset, std::span<const std::byte> bytes) -> Status {
        hash.Update(bytes);
        return output ? output->WriteAt(offset, bytes) : Status{};
    }, {.threads = 1}));
    if (output) {
        Checked(output->Close());
    }
    return hash.Finish();
}

class NspInputs {
   public:
    explicit NspInputs(const ImportPaths& paths)
        : base_(std::make_shared<nx::FileStorage>(Checked(InputFile::Open(paths.nsp)))),
          base_stamp_(Checked(base_->Stamp())),
          update_(paths.update.empty() ? nullptr :
                  std::make_shared<nx::FileStorage>(Checked(InputFile::Open(paths.update)))),
          update_stamp_(update_ ? Checked(update_->Stamp()) : std::string{}) {}

    nx::NspProgram OpenProgram(const fs::path& key_file, std::optional<std::uint64_t> title = std::nullopt) const {
        const auto keys = key_file.empty() ? nx::KeySet{} : Checked(nx::KeySet::Load(key_file));
        return Checked(nx::OpenBaseNsp(base_, keys, title, update_));
    }

    Json Receipt(const Workspace& workspace) const {
        // Keep the existing receipt format for base-only builds.
        auto value = Json::array({base_stamp_});
        if (update_) {
            value.push_back(update_stamp_);
        }
        value.push_back(ToHex(workspace.manifest_sha256));
        return value;
    }

    void CheckUnchanged() const {
        if (Checked(base_->Stamp()) != base_stamp_ || (update_ && Checked(update_->Stamp()) != update_stamp_)) {
            throw std::runtime_error("an NSP changed during extraction");
        }
    }

   private:
    std::shared_ptr<nx::FileStorage> base_;
    std::string base_stamp_;
    std::shared_ptr<nx::FileStorage> update_;
    std::string update_stamp_;
};

// Read the effective files in both modes. An empty destination checks existing data without overwriting it.
Workspace ExtractNspWorkspace(const nx::NspProgram& program, const fs::path& destination, Json& receipts,
                              const lift::PortProfile* profile = nullptr, const Workspace* previous = nullptr) {
    const auto prepare = [&](const nx::Storage& file, const std::string& relative) {
        const auto target = destination.empty() ? fs::path{} : destination / relative;
        std::cout << (target.empty() ? "Checking NSP " : "Extracting NSP ") << relative << '\n' << std::flush;
        const auto digest = DigestStorage(file, target);
        if (!target.empty()) {
            receipts["data/" + relative] = ToHex(digest) + " " + FileStamp(target);
        }
        return digest;
    };

    Workspace workspace{};
    workspace.title_id = program.title_id;
    for (const auto& entry : program.exefs.entries()) {
        const auto file = Checked(program.exefs.OpenEntry(entry));
        auto build_id = nx::ReadNsoBuildId(*file);
        if (!build_id && build_id.error().code() == Errc::kInvalidArgument && entry.name != "main") {
            continue;
        }
        if (!IsWorkspaceName(entry.name) || !lift::IsPortModuleName(entry.name) ||
            workspace.modules.size() == kMaxWorkspaceModules || file->Size() > 2 * nx::kMaxNsoImageSize) {
            throw std::runtime_error("unsupported ExeFS module " + entry.name);
        }
        workspace.modules.push_back({entry.name, Checked(std::move(build_id)), prepare(*file, "exefs/" + entry.name)});
    }
    const auto main = std::ranges::find(workspace.modules, "main", &WorkspaceModule::name);
    if (main == workspace.modules.end()) {
        throw std::runtime_error("the NSP has no main NSO");
    }
    std::rotate(workspace.modules.begin(), main, main + 1);
    if (profile) {
        SelectRevision(*profile, workspace);
    } else if (previous) {
        workspace.revision = previous->revision;
    }
    if (previous && !SameExefs(*previous, workspace)) {
        throw std::runtime_error("the output folder has a different title or ExeFS revision. Choose a new --out directory.");
    }
    if (program.romfs) {
        workspace.romfs = WorkspaceRomfs{program.romfs->Size(), prepare(*program.romfs, "romfs.bin")};
    }
    if (previous && previous->romfs != workspace.romfs) {
        throw std::runtime_error("the output folder has different prepared data. Choose a new --out directory.");
    }
    return workspace;
}

Workspace PrepareNspData(const BuildPaths& paths, const lift::PortProfile& profile, const fs::path& product,
                         bool installed, Json& receipts) {
    const NspInputs input(paths);
    const auto data = product / "data";
    auto previous = ReadWorkspace(data);
    if (installed && !previous) {
        throw std::runtime_error("the output folder needs a valid data manifest to rebuild in place");
    }
    if (previous && receipts["nsp"] == input.Receipt(*previous)) {
        input.CheckUnchanged();
        std::cout << "Reusing NSP extraction\n";
        return *std::move(previous);
    }

    const auto program = input.OpenProgram(paths.keys, profile.title_id);
    if (!installed) {
        // Work directly in the unpublished play folder so the extracted data is moved into place.
        ResetStagedGame(product, {paths.nsp, paths.update, paths.keys});
    }
    const auto workspace = ExtractNspWorkspace(program, installed ? fs::path{} : data, receipts,
                                               &profile, installed ? &*previous : nullptr);
    input.CheckUnchanged();
    if (!installed) {
        Checked(WriteWorkspace(data, workspace));
        previous = ReadWorkspace(data);
    }
    auto result = Checked(std::move(previous));
    receipts["nsp"] = input.Receipt(result);
    return result;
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
    auto patches = Json::array();
    for (const auto& patch : port.patches) {
        patches.push_back({patch.offset, patch.expected, patch.replacement});
    }
    auto ranges = Json::array();
    for (const auto& range : port.analysis.data_ranges) {
        ranges.push_back({range.begin, range.end});
    }
    auto tables = Json::array();
    for (const auto& [branch, targets] : port.analysis.jump_tables) {
        tables.push_back({branch, targets});
    }
    const auto key = Json::array({lifter_digest, port.module, ToHex(port.build_id), ToHex(port.sha256), entry,
                                  port.entries, bindings(port.hooks), bindings(port.takeovers),
                                  bindings(port.symbol_takeovers), patches, ranges, tables,
                                  port.fallback_on_unsupported, port.analysis.discover_entries}).dump();
    return ToHex(Sha256Of(std::as_bytes(std::span(key))));
}

std::vector<std::string> PrepareLiftedModule(const lift::PortRevision& port, const std::string& lifter_digest,
                                              const fs::path& input, const fs::path& generated, Json& receipt) {
    const auto key = LiftKey(port, lifter_digest);
    const auto descriptor = port.module + ".c";
    const auto chunk_file = [&](std::uint64_t offset) { return std::format("chunks/{}/{:x}.c", port.module, offset); };
    std::vector<std::string> sources{descriptor};
    if (receipt.is_object() && receipt["key"] == key && receipt["chunks"].is_array() && !receipt["chunks"].empty() &&
        receipt["files"].is_object()) {
        const auto& offsets = receipt["chunks"];
        if (std::ranges::all_of(offsets, [](const auto& offset) { return offset.is_number_unsigned(); })) {
            for (const auto& offset : offsets) {
                sources.push_back(chunk_file(offset.template get<std::uint64_t>()));
            }
            const auto& files = receipt["files"];
            if (std::ranges::all_of(sources, [&](const std::string& name) {
                    const auto stamp = files.find(name);
                    const auto path = generated / name;
                    return stamp != files.end() && fs::is_regular_file(path) && *stamp == FileStamp(path);
                })) {
                std::cout << "Reusing lifted " << port.module << '\n';
                return sources;
            }
        }
    }
    sources.resize(1);
    fs::create_directories(generated / "chunks" / port.module);
    auto offsets = Json::array();
    const auto chunk_sink = [&](std::uint64_t offset, std::string_view source) {
        sources.push_back(chunk_file(offset));
        offsets.push_back(offset);
        WriteTextIfChanged(generated / sources.back(), source);
    };
    WriteTextIfChanged(generated / descriptor, LiftModule(port, input, {}, chunk_sink));
    auto files = Json::object();
    for (const auto& source : sources) {
        files[source] = FileStamp(generated / source);
    }
    receipt = {{"key", key}, {"chunks", std::move(offsets)}, {"files", std::move(files)}};
    return sources;
}

void PruneStaleChunks(const fs::path& generated, const std::unordered_set<std::string>& active) {
    const auto chunks = generated / "chunks";
    if (!fs::is_directory(fs::symlink_status(generated)) || !fs::is_directory(fs::symlink_status(chunks))) {
        return;
    }
    for (const auto& module : fs::directory_iterator(chunks)) {
        if (!fs::is_directory(module.symlink_status()) || !lift::IsPortModuleName(module.path().filename().string())) {
            continue;
        }
        for (const auto& file : fs::directory_iterator(module.path())) {
            const auto& path = file.path();
            if (path.extension() != ".c" || !fs::is_regular_file(file.symlink_status()) ||
                active.contains(path.lexically_relative(generated).generic_string())) {
                continue;
            }
            const auto stem = path.stem().string();
            if (stem.empty() || stem.size() > 16 || (stem.size() > 1 && stem.front() == '0') ||
                stem.find_first_not_of("0123456789abcdef") != std::string::npos) {
                continue;
            }
            std::array<char, lift::kGeneratedCHeader.size()> header;
            {
                std::ifstream input(path, std::ios::binary);
                if (!input.read(header.data(), header.size()) ||
                    std::string_view(header.data(), header.size()) != lift::kGeneratedCHeader) {
                    continue;
                }
            }
            std::error_code error;
            fs::remove(path, error);
            if (error) {
                std::cerr << "Cannot remove stale generated chunk " << path << " (" << error.message() << ")\n";
            }
        }
    }
}

void GenerateLauncherInputs(const Workspace& workspace, const lift::PortRuntime& runtime, const fs::path& output) {
    std::string source =
        "/* Generated by Biwa. */\n#include \"biwa/game/launch.h\"\n#include \"biwa/runtime/boot.h\"\n\n";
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
    source += "const std::span<const BiwaNsoProgram* const> kGamePrograms = programs;\n\n";
    source += "void ConfigurePortBoot(runtime::BootOptions& options) {\n";
    if (runtime.stack_size) {
        source += std::format("    options.stack_size = UINT64_C({});\n", *runtime.stack_size);
    }
    if (runtime.heap_capacity) {
        source += std::format("    options.heap_capacity = UINT64_C({});\n", *runtime.heap_capacity);
    }
    if (runtime.system_resource_size) {
        source += std::format("    options.system_resource_size = UINT64_C({});\n", *runtime.system_resource_size);
    }
    if (runtime.max_blocks) {
        source += std::format("    options.max_blocks = UINT64_C({});\n", *runtime.max_blocks);
    }
    if (runtime.run_main_initializers) {
        source += std::format("    options.run_main_initializers = {};\n", *runtime.run_main_initializers);
    }
    if (runtime.apply_main_relocations) {
        source += std::format("    options.apply_main_relocations = {};\n", *runtime.apply_main_relocations);
    }
    if (runtime.boot_rtld) {
        source += "    options.boot_rtld = true;\n";
    }
    if (runtime.main_thread_handle) {
        source += std::format("    options.identity.thread_handle = UINT32_C({});\n", *runtime.main_thread_handle);
    }
    source += "}\n\n}  // namespace biwa::game\n";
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
                    const fs::path& port, Json& saved_configuration) {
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
    std::vector<fs::path> arguments{
        "-S", sdk, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", generated_arg, port_arg,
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

constexpr auto kImportReceipt = ".biwa-import.json";

template <typename Prepare>
void PublishWorkspace(const fs::path& output, Prepare prepare) {
    fs::create_directories(output.parent_path());
    auto staging = output;
    staging += std::format(".biwa-tmp-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    if (!fs::create_directory(staging)) {
        throw std::runtime_error("cannot create a temporary workspace at " + staging.string());
    }
    try {
        fs::create_directory(staging / "exefs");
        prepare(staging);
        if (fs::exists(fs::symlink_status(output))) {
            throw std::runtime_error("output appeared during preparation at " + output.string());
        }
        fs::rename(staging, output);
    } catch (...) {
        std::error_code cleanup_error;
        fs::remove_all(staging, cleanup_error);
        throw;
    }
}

std::uint64_t ExefsProgramId(const fs::path& directory) {
    const auto npdm = Checked(nx::OpenFileStorage(directory / "main.npdm"));
    if (npdm->Size() < 0x80) {
        throw std::runtime_error("main.npdm has a truncated META header");
    }
    const auto header = Checked(nx::ReadStruct<std::array<std::byte, 0x80>>(*npdm, 0));
    std::uint32_t offset, size;
    std::memcpy(&offset, header.data() + 0x70, sizeof(offset));
    std::memcpy(&size, header.data() + 0x74, sizeof(size));
    if (std::memcmp(header.data(), "META", 4) != 0 || offset < header.size() || size < 0x40 ||
        !nx::RangeFits(offset, size, npdm->Size()) ||
        Checked(nx::ReadStruct<std::array<char, 4>>(*npdm, offset)) != std::array{'A', 'C', 'I', '0'}) {
        throw std::runtime_error("main.npdm has an invalid META or ACI0 header");
    }
    return Checked(nx::ReadStruct<std::uint64_t>(*npdm, std::uint64_t{offset} + 0x10));
}

void PrepareExefs(const PreparePaths& paths, const fs::path& output) {
    struct Source {
        std::string relative;
        std::string module;
        std::shared_ptr<const nx::FileStorage> file;
        Sha256Digest build_id;
    };
    const auto title = ExefsProgramId(paths.exefs);
    std::vector<Source> sources;
    for (const auto& entry : fs::directory_iterator(paths.exefs)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        auto name = entry.path().filename().string();
        auto file = std::make_shared<nx::FileStorage>(Checked(InputFile::Open(entry.path())));
        auto pin = nx::ReadNsoBuildId(*file);
        if (!pin && pin.error().code() == Errc::kInvalidArgument && name != "main") {
            continue;
        }
        if (!IsWorkspaceName(name) || !lift::IsPortModuleName(name) || sources.size() == kMaxWorkspaceModules ||
            file->Size() > 2 * nx::kMaxNsoImageSize) {
            throw std::runtime_error("unsupported ExeFS module " + name);
        }
        sources.push_back({"exefs/" + name, std::move(name), std::move(file), Checked(std::move(pin))});
    }
    std::ranges::sort(sources, {}, &Source::module);
    const auto main = std::ranges::find(sources, "main", &Source::module);
    if (main == sources.end()) {
        throw std::runtime_error("the ExeFS has no main NSO");
    }
    std::rotate(sources.begin(), main, main + 1);
    if (!paths.romfs.empty()) {
        sources.push_back({"romfs.bin", {}, std::make_shared<nx::FileStorage>(Checked(InputFile::Open(paths.romfs))), {}});
    }
    const auto source_receipt = [&] {
        auto stamps = Json::object();
        for (const auto& source : sources) {
            stamps[source.relative] = Checked(source.file->Stamp());
        }
        return Json::array({title, std::move(stamps)});
    };
    const auto stamp = source_receipt();
    const auto check_unchanged = [&] {
        if (source_receipt() != stamp || ExefsProgramId(paths.exefs) != title) {
            throw std::runtime_error("the ExeFS inputs changed during preparation");
        }
    };
    const auto prepare = [&](const fs::path& staging, Json& receipts) {
        Workspace workspace{.title_id = title};
        for (const auto& source : sources) {
            const auto target = staging.empty() ? fs::path{} : staging / source.relative;
            std::cout << (target.empty() ? "Checking " : "Copying ") << source.relative << '\n';
            const auto sha = DigestStorage(*source.file, target);
            if (!target.empty()) {
                receipts["data/" + source.relative] = ToHex(sha) + " " + FileStamp(target);
            }
            if (source.module.empty()) {
                workspace.romfs = WorkspaceRomfs{source.file->Size(), sha};
            } else {
                workspace.modules.push_back({source.module, source.build_id, sha});
            }
        }
        return workspace;
    };
    if (fs::exists(fs::symlink_status(output))) {
        const auto previous = Checked(ReadWorkspace(output));
        const auto saved = ReadJson(output / kImportReceipt);
        auto receipts = saved && saved->is_object() ? *saved : Json::object();
        if (previous.title_id != title || (receipts["exefs"] != stamp && !SameGameData(prepare({}, receipts), previous))) {
            throw std::runtime_error("the output folder has different prepared data. Choose a new --out directory.");
        }
        ForEachWorkspaceFile(previous, [&](const std::string& relative, const Sha256Digest& sha,
                                           std::optional<std::uint64_t> size, std::string_view name) {
            VerifyPreparedFile(output / relative, sha, size, name, receipts["data/" + relative]);
        });
        check_unchanged();
        receipts["exefs"] = stamp;
        if (!saved || receipts != *saved) {
            Checked(WriteJson(output / kImportReceipt, receipts));
        }
        std::cout << "Reusing prepared ExeFS in " << output << '\n';
        return;
    }
    PublishWorkspace(output, [&](const fs::path& staging) {
        auto receipts = Json::object();
        const auto workspace = prepare(staging, receipts);
        check_unchanged();
        Checked(WriteWorkspace(staging, workspace));
        receipts["exefs"] = stamp;
        Checked(WriteJson(staging / kImportReceipt, receipts));
    });
    std::cout << std::format("Prepared title {:016x} in ", title) << output << '\n';
}

}  // namespace

void PrepareWorkspace(std::span<char* const> arguments) {
    const auto paths = ParsePreparePaths(arguments);
    const auto output = ResolveOutput(paths.output);
    if (!paths.exefs.empty()) {
        return PrepareExefs(paths, output);
    }
    const NspInputs input(paths);
    if (fs::exists(fs::symlink_status(output))) {
        const auto workspace = Checked(ReadWorkspace(output));
        const auto saved = ReadJson(output / kImportReceipt);
        auto receipts = saved && saved->is_object() ? *saved : Json::object();
        const auto receipt = input.Receipt(workspace);
        if (receipts["nsp"] != receipt) {
            const auto program = input.OpenProgram(paths.keys);
            ExtractNspWorkspace(program, {}, receipts, nullptr, &workspace);
        }
        ForEachWorkspaceFile(workspace, [&](const std::string& relative, const Sha256Digest& digest,
                                           std::optional<std::uint64_t> size, std::string_view name) {
            VerifyPreparedFile(output / relative, digest, size, name, receipts["data/" + relative]);
        });
        input.CheckUnchanged();
        receipts["nsp"] = receipt;
        if (!saved || receipts != *saved) {
            Checked(WriteJson(output / kImportReceipt, receipts));
        }
        std::cout << "Reusing NSP extraction in " << output << '\n';
        return;
    }

    const auto program = input.OpenProgram(paths.keys);
    PublishWorkspace(output, [&](const fs::path& staging) {
        auto receipts = Json::object();
        const auto workspace = ExtractNspWorkspace(program, staging, receipts);
        input.CheckUnchanged();
        Checked(WriteWorkspace(staging, workspace));
        receipts["nsp"] = input.Receipt(Checked(ReadWorkspace(staging)));
        Checked(WriteJson(staging / kImportReceipt, receipts));
    });
    std::cout << std::format("Prepared title {:016x} in ", program.title_id) << output << '\n';
}

void BuildGame(std::span<char* const> arguments) {
    const auto paths = ParseBuildPaths(arguments);
    const auto output = ResolveOutput(paths.output);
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

    const auto profile = lift::ReadPortProfile(port / "port.json");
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

    const auto pending = directory / "game";
    const auto& product = installed ? output : pending;
    const auto source = paths.nsp.empty() ? paths.workspace : product / "data";
    auto workspace = paths.nsp.empty() ? Checked(ReadWorkspace(source))
                                      : PrepareNspData(paths, profile, product, installed, receipts);
    const auto& modules = SelectRevision(profile, workspace);
    std::cout << std::format("Building {} revision {}\n", name, workspace.revision) << std::flush;
    workspace = PrepareGameData(source, workspace, product, installed, receipts);
    save_receipts();

    const auto generated = directory / "generated";
    fs::create_directories(generated);
    const auto lifter_digest = ToHex(Sha256Of(Checked(ReadFileBytes(lifter))));
    std::string sources = "# Generated by Biwa.\nset(biwa_generated_sources\n";
    std::unordered_set<std::string> active_sources;
    for (const auto& module : workspace.modules) {
        for (const auto& source : PrepareLiftedModule(modules.at(module.name), lifter_digest,
                 product / "data" / "exefs" / module.name, generated, receipts["lift/" + module.name])) {
            sources += "    " + source + "\n";
            active_sources.insert(source);
        }
    }
    WriteTextIfChanged(generated / "sources.cmake", sources + ")\n");
    GenerateLauncherInputs(workspace, modules.at("main").runtime, generated / "game.cpp");
    save_receipts();

    const auto build = directory / "build";
    ConfigureBuild(sdk, build, generated, port, receipts["cmake"]);
    save_receipts();
    RunCmake({"--build", build});
    PruneStaleChunks(generated, active_sources);
    const auto native = build / ("biwa-game" + std::string(kExeSuffix));
    PublishExecutable(native, output, pending, exe_name, installed, receipts["executable"]);
    save_receipts();
}

}  // namespace biwa::tools
