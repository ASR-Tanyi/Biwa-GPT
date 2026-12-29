// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <map>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/runtime/memory.h"
#include "biwa/runtime/module.h"

namespace biwa::nx {
class Storage;
}

namespace biwa::runtime {

inline constexpr std::uint64_t kBootStackPageSize = 4096;
inline constexpr std::uint64_t kMaxBootStackSize = 64 * UINT64_C(1024) * 1024;
inline constexpr std::uint64_t kHeapGranularity = 2 * UINT64_C(1024) * 1024;
inline constexpr std::uint64_t kMaxHeapSize = 4 * UINT64_C(1024) * 1024 * 1024;
inline constexpr std::uint64_t kMaxSystemResourceSize = 0x1fe00000;
inline constexpr std::size_t kGuestTlrSize = 0x200;
inline constexpr std::size_t kGuestTlrHandleOffset = 0x110;
inline constexpr std::uint64_t kGuestApplicationCoreMask = 0x7;  // Horizon application cores 0 through 2.

struct BootImport {
    std::string_view symbol;
    std::size_t thunk;  // Index into BootOptions::thunks.
};

struct BootModule {
    std::string_view name;
    std::filesystem::path path;
    std::uint64_t base;
    const BiwaNsoProgram* program;
    bool run_initializers = true;  // Set false when guest startup owns this image's initialization.
};

struct BootIdentity {
    std::uint64_t process_id = 1;
    std::uint64_t thread_id = 1;
    // A nonzero handle names the main thread and is passed to guest startup in X1.
    std::uint32_t thread_handle = 0;
    std::uint64_t program_id = 0;
};

struct BootOptions {
    std::uint64_t base = UINT64_C(0x7100000000);
    std::uint64_t max_blocks = 0;  // Zero leaves execution unbounded.
    std::uint64_t stack_size = 1024 * UINT64_C(1024);  // Page-aligned byte size.
    void* port_data = nullptr;
    std::uint64_t thunk_base = 0;
    std::span<const BiwaGuestThunk> thunks{};
    std::span<const BootImport> imports{};
    // Pinned companion images in import lookup order. Initialization uses reverse order.
    std::span<const BootModule> companions{};
    bool run_main_initializers = true;
    bool apply_main_relocations = true;  // Disable for a self-relocating standalone guest CRT.
    bool contiguous_modules = false;  // Place the NSOs starting at base and assign companion bases.
    bool boot_rtld = false;  // Run the guest loader with contiguous modules and guest-owned fixups.
    BootIdentity identity{};
    // Guest heap base and capacity, both 2 MiB aligned. Heap and alias pages share the backing budget.
    std::uint64_t heap_base = UINT64_C(0x4000000000);
    std::uint64_t heap_capacity = 256 * UINT64_C(1024) * 1024;
    // Kernel resource reservation in bytes. A nonzero reservation enables alias memory.
    std::uint64_t system_resource_size = 0;
    // LanguageCode returned by the headless settings service, at most seven bytes.
    std::string_view settings_language_code = "en-US";
    std::filesystem::path romfs_image{};  // Optional read-only data storage for this process.
    std::shared_ptr<const nx::Storage> romfs_storage{};  // Use this storage in place of a file path.
    std::filesystem::path shared_fonts_directory{};  // Optional per-face TTF or BFTTF overrides.
    std::filesystem::path save_directory{};  // Root for per-title and per-account save directories.
    bool ephemeral_save = false;  // Create a private save root for this launch.
    std::ostream* debug_output = nullptr;  // Optional sink for guest OutputDebugString bytes.
    bool fastmem = false;  // Reserve the guest window before loading any images.
    bool cooperative_threads = false;  // Deterministic single-host-thread execution for tests.
    std::ostream* diagnostic_output = nullptr;  // Human-readable guest call sites and backtraces.
    std::ostream* trace_output = nullptr;  // One JSON object per line, including successful calls.
    bool collect_coverage = true;
    std::ostream* fallback_profile = nullptr;
    std::filesystem::path dump_audio{};
    bool audio_playback = false;
    std::stop_token window_close{};
    // Optional live progress counter owned by the caller until BootNso returns.
    const std::atomic_size_t* frame_counter = nullptr;
    std::chrono::seconds progress_timeout{};
    bool strict_ipc = false;  // Stop on unknown IPC calls, unsupported HIPC layouts, or RomFS failures.
};

struct AudioOutputStats {
    bool started = false;
    std::uint64_t callbacks = 0, blocks = 0, underruns = 0, dropped_blocks = 0;
    double max_gap_ms = 0;
};

struct BootReport {
    AudioOutputStats audio;
    BiwaCpu cpu{};
    BiwaNsoResult result = BIWA_NSO_INVALID_PROGRAM;
    std::uint64_t fault_address = 0;
    std::uint16_t svc = 0;
    std::size_t interpreted_instructions = 0;
    std::size_t initializers_scheduled = 0;
    std::size_t initializers_completed = 0;
    std::vector<std::uint64_t> coverage;  // sorted main-relative fallback entry offsets
    std::map<std::string, std::vector<std::uint64_t>> companion_coverage;
};

// The launcher observes ExitProcess as a terminal SVC.
inline constexpr std::uint32_t kMainThreadHandle = 0x40;
inline constexpr std::uint32_t kCurrentThreadHandle = 0xffff8000;
inline constexpr std::uint32_t kCurrentProcessHandle = 0xffff8001;
inline constexpr std::uint16_t kSvcExitProcess = 0x07;
inline constexpr std::uint16_t kSvcBreak = 0x26;

Result<GuestMemory> LoadBootImage(const std::filesystem::path& path, const BiwaNsoProgram& program,
                                 std::uint64_t base);
Result<BootReport> BootNso(const std::filesystem::path& path, const BiwaNsoProgram& program, BootOptions options = {});

}  // namespace biwa::runtime
