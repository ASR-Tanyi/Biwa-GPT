// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "biwa/core/file.h"
#include "biwa/core/sha256.h"
#include "biwa/runtime/boot.h"
#include "biwa/runtime/mem_access.h"

extern "C" const BiwaNsoProgram biwa_nso_program;
extern "C" const BiwaNsoProgram biwa_nso_program_peer;

namespace {

using biwa::runtime::GuestAccess;
using biwa::runtime::GuestMemory;

constexpr std::uint64_t kBase = 0x240000;
constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;

bool ReadGuest(void* state, std::uint64_t address, void* dest, std::size_t size) {
    return static_cast<GuestMemory*>(state)->Read(address, {static_cast<std::byte*>(dest), size});
}

bool WriteGuest(void* state, std::uint64_t address, const void* data, std::size_t size) {
    return static_cast<GuestMemory*>(state)->Write(address, {static_cast<const std::byte*>(data), size});
}

bool ReadExclusive(void* state, std::uint64_t address, void* dest, std::size_t size) {
    return static_cast<GuestMemory*>(state)->ReadExclusive(address, {static_cast<std::byte*>(dest), size});
}

bool WriteExclusive(void* state, std::uint64_t address, const void* data, std::size_t size, bool* stored) {
    return static_cast<GuestMemory*>(state)->WriteExclusive(
        address, {static_cast<const std::byte*>(data), size}, *stored);
}

bool TestFallbackGaps() {
    // An interpreted loop may branch to either boundary of its gap, to
    // another module without compiled code, or back to a compiled resume PC.
    constexpr auto peer = kBase + 0x2000;
    const BiwaNsoBlock blocks[] = {
        {0, [](BiwaCpu* cpu, BiwaNsoContext*) {
            cpu->pc = ++cpu->x[0] == 1 ? kBase + 8 : peer;
            return BIWA_NSO_OK;
        }},
        {16, [](BiwaCpu* cpu, BiwaNsoContext*) {
            cpu->pc = ++cpu->x[1] == 1 ? kBase + 4 : cpu->x[30];
            return BIWA_NSO_OK;
        }, nullptr, true}
    };
    const BiwaNsoProgram main{0, 64, blocks, std::size(blocks)}, companion{0, 64};
    const BiwaNsoLoadedModule modules[]{{&main, kBase}, {&companion, peer}};
    BiwaCpu cpu{};
    BiwaNsoContext context{};
    context.fallback = [](BiwaCpu* cpu, BiwaNsoContext* ctx, bool entry) {
        ++cpu->x[2];
        if (entry) ++cpu->x[3];
        if (cpu->pc == peer && ctx->base == peer) cpu->pc = kBase + 12;
        else if (cpu->pc == kBase + 4) cpu->pc = kBase;
        else if (cpu->pc == kBase + 8 || cpu->pc == kBase + 12) cpu->pc += 4;
        else return BIWA_NSO_MISSING_BLOCK;
        return BIWA_NSO_OK;
    };
    const auto result = biwa_nso_execute_modules(modules, 2, &cpu, &context, UINT64_MAX - 3, 9);
    return result == BIWA_NSO_OK && cpu.x[0] == 2 && cpu.x[1] == 2 && cpu.x[2] == 5 && cpu.x[3] == 4;
}

bool TestPermissions() {
    GuestMemory guest;
    const std::array data{std::byte{3}, std::byte{4}};
    std::array<std::byte, 2> observed{};
    if (!guest.Map(0x10, data.size(), kReadWrite, data) || guest.Map(0x11, 2, kReadWrite) ||
        guest.Map(UINT64_MAX - 1, 8, kReadWrite) || guest.Write(0x11, data) ||
        !guest.Read(0x10, observed) || observed != data) {
        std::cerr << "Overlapping and out-of-range accesses must leave the mapping intact\n";
        return false;
    }
    using biwa::runtime::GuestMemoryType;
    using biwa::runtime::GuestProtectionResult;
    constexpr std::uint64_t base = 0x4000;
    constexpr auto page = biwa::runtime::kBootStackPageSize;
    const auto middle = base + page;
    if (!guest.Map(base, 3 * page, kReadWrite, {}, GuestMemoryType::kCodeData) ||
        !guest.Write(middle, data) ||
        guest.UpdateCodeDataProtection(middle, page, GuestAccess::kRead, false) != GuestProtectionResult::kOk ||
        guest.UpdateCodeDataProtection(middle, page, {}, true) != GuestProtectionResult::kOk ||
        guest.UpdateCodeDataProtection(middle, page, kReadWrite, false) != GuestProtectionResult::kInvalidRange ||
        guest.UpdateCodeDataProtection(base, 2 * page, GuestAccess::kRead, false) != GuestProtectionResult::kInvalidRange ||
        guest.Write(middle, data) || !guest.Write(base, data) || !guest.Write(middle + page, data) ||
        !guest.Read(middle, observed) || observed != data) {
        std::cerr << "RELRO protection must preserve bytes and neighboring mappings and reject further writes\n";
        return false;
    }
    const auto relro = guest.Query(middle);
    if (relro.address != middle || relro.size != page || relro.access != GuestAccess::kRead ||
        relro.attributes != biwa::runtime::kPermissionLocked) {
        std::cerr << "The memory query must report RELRO attributes and boundaries\n";
        return false;
    }
    return true;
}

bool TestPairFaults() {
    constexpr std::uint64_t base = 0x5000;
    constexpr std::uint32_t store = 0xa9bf0fe0;  // stp x0, x3, [sp, #-16]!
    constexpr std::uint32_t load = 0xa8c11fe0;   // ldp x0, x7, [sp], #16
    const std::array<std::uint64_t, 2> initial{1, 2};
    GuestMemory guest;
    if (!guest.Map(base, sizeof(initial), kReadWrite, std::as_bytes(std::span(initial)))) {
        return false;
    }
    BiwaNsoContext context{.state = &guest, .read = ReadGuest, .write = WriteGuest};
    BiwaCpu cpu{};
    cpu.x[0] = 11;
    cpu.x[3] = 22;
    cpu.x[7] = 33;
    cpu.sp = base + 24;
    std::array<std::uint64_t, 2> saved{};
    if (biwa_nso_load_store(&cpu, &context, store) != BIWA_NSO_MEMORY_FAULT || cpu.sp != base + 24 ||
        context.fault_address != base + 8 ||
        !guest.Read(base, std::as_writable_bytes(std::span(saved))) || saved != initial) {
        std::cerr << "A pair store that crosses a mapping must leave memory and SP intact\n";
        return false;
    }
    cpu.sp = base + 8;
    if (biwa_nso_load_store(&cpu, &context, load) != BIWA_NSO_MEMORY_FAULT || cpu.sp != base + 8 ||
        context.fault_address != base + 8 || cpu.x[0] != 11 || cpu.x[7] != 33) {
        std::cerr << "A pair load that crosses a mapping must leave both destinations and SP intact\n";
        return false;
    }
    return true;
}

bool TestExclusives() {
    constexpr std::uint64_t base = 0x6000;
    constexpr auto read_only = base + 0x100;
    constexpr std::array<std::uint64_t, 2> initial{0xa1, 0x2222};
    GuestMemory guest;
    if (!guest.Map(base, sizeof(initial), kReadWrite, std::as_bytes(std::span(initial))) ||
        !guest.Map(read_only, sizeof(initial), GuestAccess::kRead, std::as_bytes(std::span(initial)))) {
        return false;
    }
    BiwaNsoContext context{
        .state = &guest, .read = ReadGuest, .write = WriteGuest,
        .read_exclusive = ReadExclusive, .write_exclusive = WriteExclusive,
    };
    BiwaCpu cpu{};
    cpu.x[1] = base;
    cpu.x[3] = 0x55;
    const auto execute = [&](std::uint32_t word) { return biwa_nso_load_store(&cpu, &context, word); };
    constexpr std::uint32_t ldxr = 0xc85f7c20;  // ldxr x0, [x1]
    constexpr std::uint32_t stxr = 0xc8027c23;  // stxr w2, x3, [x1]
    constexpr std::uint32_t clrex = 0xd5033f5f;
    constexpr std::array same_byte{std::byte{0}};
    std::array<std::uint64_t, 2> observed{};
    const auto read = [&] { return guest.Read(base, std::as_writable_bytes(std::span(observed))); };
    if (execute(ldxr) != BIWA_NSO_OK || cpu.x[0] != initial[0] || !cpu.excl.valid ||
        !guest.Write(base + 3, same_byte) || execute(stxr) != BIWA_NSO_OK || cpu.x[2] != 1 ||
        cpu.excl.valid || !read() || observed != initial) {
        std::cerr << "The exclusive store must fail after an overlapping same-value write\n";
        return false;
    }
    if (execute(ldxr) != BIWA_NSO_OK || !guest.Write(base + 8, same_byte) ||
        execute(stxr) != BIWA_NSO_OK || cpu.x[2] != 0 || !read() ||
        observed != std::array<std::uint64_t, 2>{0x55, 0x2200} ||
        execute(ldxr) != BIWA_NSO_OK || execute(clrex) != BIWA_NSO_OK ||
        execute(stxr) != BIWA_NSO_OK || cpu.x[2] != 1 || cpu.excl.valid) {
        std::cerr << "Retry must succeed after reacquiring, and CLREX must discard the new reservation\n";
        return false;
    }
    if (execute(ldxr) != BIWA_NSO_OK || biwa_nso_svc(&cpu, &context, 7) != BIWA_NSO_SUPERVISOR_CALL ||
        cpu.pc != 4 || cpu.excl.valid || execute(stxr) != BIWA_NSO_OK || cpu.x[2] != 1) {
        std::cerr << "SVC must clear the exclusive monitor before resuming execution\n";
        return false;
    }

    constexpr std::uint32_t ldaxp = 0xc87f9424;  // ldaxp x4, x5, [x1]
    constexpr std::uint32_t stlxp = 0xc8229424;  // stlxp w2, x4, x5, [x1]
    if (execute(ldaxp) != BIWA_NSO_OK || cpu.x[4] != 0x55 || cpu.x[5] != 0x2200 || cpu.excl.size != 16) {
        std::cerr << "The load-acquire pair must read both 64-bit elements into one reservation\n";
        return false;
    }
    cpu.x[4] = 0x1234;
    cpu.x[5] = 0x5678;
    if (execute(stlxp) != BIWA_NSO_OK || cpu.x[2] != 0 || cpu.excl.valid || !read() ||
        observed != std::array<std::uint64_t, 2>{0x1234, 0x5678}) {
        std::cerr << "The store-release pair must write both elements and consume the reservation\n";
        return false;
    }

    constexpr std::uint32_t ldarh = 0x48dffc24;   // ldarh w4, [x1]
    constexpr std::uint32_t stlrb = 0x089ffc23;   // stlrb w3, [x1]
    constexpr std::uint32_t ldaxrb = 0x085ffc24;  // ldaxrb w4, [x1]
    constexpr std::uint32_t stlxrb = 0x0802fc23;  // stlxrb w2, w3, [x1]
    if (execute(stlrb) != BIWA_NSO_OK || execute(ldarh) != BIWA_NSO_OK || cpu.x[4] != 0x1255 ||
        execute(ldaxrb) != BIWA_NSO_OK || cpu.x[4] != 0x55 || cpu.excl.size != 1) {
        std::cerr << "Ordered subword accesses must use their encoded sizes\n";
        return false;
    }
    cpu.x[3] = 0x1aa;
    if (execute(stlxrb) != BIWA_NSO_OK || cpu.x[2] != 0 || !read() || observed[0] != 0x12aa) {
        std::cerr << "The byte-exclusive store must truncate its source\n";
        return false;
    }

    cpu.x[1] = base + 1;
    cpu.x[0] = 123;
    if (execute(ldxr) != BIWA_NSO_MEMORY_FAULT || context.fault_address != base + 1 || cpu.x[0] != 123) {
        std::cerr << "Misaligned exclusive loads must fault before changing a register\n";
        return false;
    }

    cpu.x[1] = read_only;
    cpu.x[2] = 123;
    if (execute(ldxr) != BIWA_NSO_OK || execute(stxr) != BIWA_NSO_MEMORY_FAULT ||
        context.fault_address != read_only || cpu.x[2] != 123 || cpu.excl.valid) {
        std::cerr << "A matching exclusive store must honor write permissions and leave its status on fault\n";
        return false;
    }
    return true;
}

bool TestImage(const std::filesystem::path& path) {
    auto image = biwa::runtime::LoadBootImage(path, biwa_nso_program, kBase);
    if (!image) {
        std::cerr << image.error() << '\n';
        return false;
    }
    std::array<std::uint64_t, 4> words;
    std::array<std::uint64_t, 2> data_tail{};
    std::uint64_t bss = 1;
    std::uint32_t instruction = 0;
    const std::array write_data{std::byte{0x01}};
    if (!image->Read(kBase + 0x1000, std::as_writable_bytes(std::span(words))) ||
        words != std::array<std::uint64_t, 4>{kBase + 0x800, kBase + 0x808, 0, kBase + 0x808} ||
        !image->Read(kBase + 0x1278, std::as_writable_bytes(std::span(data_tail))) ||
        data_tail != std::array<std::uint64_t, 2>{0x38, 0} ||
        !image->Read(kBase + 0x1290, std::as_writable_bytes(std::span(&bss, 1))) || bss != 0 ||
        !image->CanAccess(kBase + 0x12bf, 1, GuestAccess::kWrite) ||
        image->CanAccess(kBase + 0x12c0, 1, GuestAccess::kWrite) ||
        image->Read(kBase + 0x600, std::as_writable_bytes(std::span(&bss, 1))) ||
        image->Write(kBase, write_data) || image->Write(kBase + 0x800, write_data) ||
        !image->Fetch(kBase, instruction) || instruction != 0x14000031 ||
        image->Fetch(kBase + 1, instruction) || image->Fetch(kBase + 0x1000, instruction)) {
        std::cerr << "The boot image should enforce its layout, permissions, and relative relocations\n";
        return false;
    }

    const std::uint64_t unmapped = kBase + 0x600;
    if (!image->Write(kBase + 0x1000, std::as_bytes(std::span(&unmapped, 1)))) {
        std::cerr << "Data should be writable\n";
        return false;
    }
    BiwaCpu cpu{};
    cpu.x[0] = 99;
    BiwaNsoContext context{.base = kBase, .state = &*image, .read = ReadGuest};
    auto fault_entry = biwa_nso_program;
    fault_entry.entry = 0x40;  // Start at the memory probe, after the fixture's startup code.
    const auto result = biwa_nso_execute(&fault_entry, &cpu, &context, UINT64_MAX - 3, 20);
    if (result != BIWA_NSO_MEMORY_FAULT || cpu.pc != kBase + 0x48 || context.fault_address != unmapped || cpu.x[0] != 99) {
        std::cerr << "A faulting load should report its PC and address without changing the destination\n";
        return false;
    }
    return true;
}

bool TestBoot(const std::filesystem::path& path) {
    const auto normal = biwa::runtime::BootNso(path, biwa_nso_program, {.base = kBase});
    if (!normal) {
        std::cerr << normal.error() << '\n';
        return false;
    }
    if (normal->result != BIWA_NSO_SUPERVISOR_CALL || normal->svc != biwa::runtime::kSvcExitProcess ||
        normal->cpu.pc != kBase + 0x88 || normal->cpu.x[0] != 42 || normal->cpu.x[1] != 0 ||
        normal->cpu.x[2] != kBase + 0x1000 || normal->cpu.x[9] != 0 ||
        normal->cpu.x[4] != 40 || normal->cpu.x[5] != UINT64_MAX || normal->cpu.x[7] != kBase + 0x808 ||
        normal->cpu.sp != UINT64_C(0x7fff010000) || normal->interpreted_instructions != 9 ||
        normal->cpu.x[10] != 1 || normal->cpu.x[12] != 0 || normal->cpu.x[8] != 0 || normal->cpu.x[17] != 32 ||
        normal->cpu.x[18] != 0x5a || normal->cpu.x[20] != 1 || normal->cpu.x[25] != 0 ||
        normal->cpu.x[23] != biwa::runtime::BootOptions{}.heap_capacity ||
        normal->cpu.x[27] != biwa::runtime::BootOptions{}.heap_base ||
        normal->cpu.tpidrro_el0 != UINT64_C(0x7fff020200) ||
        normal->cpu.tpidr_el0 != normal->cpu.tpidrro_el0 + 0x180 ||
        normal->initializers_scheduled != 1 || normal->initializers_completed != 1 ||
        normal->coverage != std::vector<std::uint64_t>{0xa0}) {
        std::cerr << "The relocated fixture should preserve pair writeback, signed loads, shifts, coverage, and the SVC\n";
        return false;
    }
    const auto fastmem = biwa::runtime::BootNso(path, biwa_nso_program, {.base = kBase, .fastmem = true});
    if (!fastmem || fastmem->result != normal->result || fastmem->svc != normal->svc ||
        fastmem->cpu.pc != normal->cpu.pc || fastmem->cpu.sp != normal->cpu.sp ||
        !std::ranges::equal(fastmem->cpu.x, normal->cpu.x) || fastmem->coverage != normal->coverage) {
        std::cerr << "The relocated fixture must produce the same state with the full guest Fastmem window\n";
        return false;
    }
    const auto cooperative = biwa::runtime::BootNso(path, biwa_nso_program, {.base = kBase, .cooperative_threads = true});
    if (!cooperative || cooperative->result != normal->result || cooperative->svc != normal->svc ||
        !std::ranges::equal(cooperative->cpu.x, normal->cpu.x) || cooperative->coverage != normal->coverage) {
        std::cerr << "Cooperative dispatch must preserve the deterministic boot fixture\n";
        return false;
    }
    auto fallback_program = biwa_nso_program;
    // The dispatcher requires a compiled main entry. Its branch enters fallback.
    fallback_program.block_count = 1;
    const auto fallback = biwa::runtime::BootNso(path, fallback_program, {.base = kBase});
    if (!fallback || fallback->result != normal->result || fallback->svc != normal->svc ||
        fallback->cpu.x[0] != normal->cpu.x[0] || fallback->cpu.x[23] != normal->cpu.x[23] ||
        fallback->interpreted_instructions <= normal->interpreted_instructions) {
        std::cerr << "Guest GetInfo must resume interpreted code with the same heap capacity as compiled code\n";
        return false;
    }
    std::ostringstream profile;
    biwa::runtime::BootOptions options{.base = kBase};
    options.collect_coverage = false;
    options.fallback_profile = &profile;
    const auto sampled = biwa::runtime::BootNso(path, biwa_nso_program, options);
    if (!sampled || !sampled->coverage.empty() || sampled->interpreted_instructions != 9 ||
        profile.str() != "# interpreted 9 stride 4093\n") return false;
    const auto limited = biwa::runtime::BootNso(path, biwa_nso_program, {.base = kBase, .max_blocks = 1});
    if (!limited || limited->result != BIWA_NSO_BLOCK_LIMIT || limited->initializers_completed != 1 ||
        limited->cpu.pc != kBase) {
        std::cerr << "The initializer and main must share the dispatch budget\n";
        return false;
    }
    BiwaCodePatch edit{0xbc, 0xb1000800, 0xb1000c00};  // ADDS X0, X0, #3 in an interpreted function.
    auto patched_program = biwa_nso_program;
    patched_program.patches = &edit;
    patched_program.patch_count = 1;
    const auto patched = biwa::runtime::BootNso(path, patched_program, {.base = kBase});
    if (!patched || patched->result != BIWA_NSO_SUPERVISOR_CALL || patched->cpu.x[0] != 43 ||
        patched->interpreted_instructions != normal->interpreted_instructions) {
        std::cerr << "The interpreter must see the checked edit to the guest image\n";
        return false;
    }
    // 0xb8 executes first as fallthrough, then three more times as a branch target.
    constexpr BiwaCodePatch loop[] = {
        {0xb4, 0x35ffffac, 0x5280008c},  // mov w12, #4
        {0xb8, 0xc8dffd6a, 0x7100058c},  // subs w12, w12, #1
        {0xbc, 0xb1000800, 0x54ffffe1},  // b.ne 0xb8
    };
    auto loop_program = biwa_nso_program;
    loop_program.patches = loop;
    loop_program.patch_count = std::size(loop);
    for (const bool fast : {false, true}) {
        const auto repeated = biwa::runtime::BootNso(path, loop_program, {.base = kBase, .fastmem = fast});
        if (!repeated || repeated->result != normal->result || repeated->svc != normal->svc ||
            repeated->cpu.x[0] != 40 || repeated->cpu.x[12] != 0 || repeated->interpreted_instructions != 15 ||
            repeated->coverage != std::vector<std::uint64_t>{0xa0, 0xb8}) {
            std::cerr << "Fallback must count cached iterations and record each taken target once\n";
            return false;
        }
    }
    edit.expected = 0;
    const auto stale_patch = biwa::runtime::BootNso(path, patched_program, {.base = kBase});
    if (stale_patch || !stale_patch.error().message().contains("code patch at 0xbc expected")) {
        std::cerr << "The loader must reject a patch with an unexpected original word\n";
        return false;
    }
    const auto delegated = biwa::runtime::BootNso(path, biwa_nso_program, {.base = kBase, .run_main_initializers = false});
    if (!delegated || delegated->result != BIWA_NSO_SUPERVISOR_CALL || delegated->initializers_scheduled != 0 ||
        delegated->cpu.x[17] != 0 || delegated->cpu.tpidr_el0 != 0 || delegated->cpu.x[18] != 0) {
        std::cerr << "A launcher that delegates startup must be able to disable the main initializer\n";
        return false;
    }
    const std::array<BiwaGuestThunk, 1> slots{nullptr};
    if (biwa::runtime::BootNso(path, biwa_nso_program,
                                {.base = kBase, .thunk_base = kBase + 0x1000, .thunks = slots})) {
        std::cerr << "Guest thunk slots must not overlap a mapped NSO segment\n";
        return false;
    }

    if (biwa::runtime::BootNso(path, biwa_nso_program,
                                {.base = kBase, .thunk_base = UINT64_C(0x7fff020000), .thunks = slots}) ||
        biwa::runtime::BootNso(path, biwa_nso_program,
                                {.base = kBase, .identity = {.thread_handle = biwa::runtime::kCurrentProcessHandle}})) {
        std::cerr << "A port cannot overlap thread-local memory or replace a kernel pseudo-handle\n";
        return false;
    }

    BiwaNsoProgram stale = biwa_nso_program;
    stale.sha256[0] ^= 1;
    if (biwa::runtime::BootNso(path, stale) || biwa::runtime::BootNso(path, biwa_nso_program, {.base = kBase + 1})) {
        std::cerr << "The loader should reject mismatched identities and unaligned bases\n";
        return false;
    }
    return true;
}

BiwaNsoResult Tick(BiwaCpu* cpu, BiwaNsoContext*) {
    cpu->x[9] = cpu->x[0] + 1;
    return BIWA_NSO_OK;
}

bool WriteVariant(const std::filesystem::path& path, std::span<const std::byte> image, BiwaNsoProgram& program) {
    const auto digest = biwa::Sha256Of(image);
    std::memcpy(program.sha256, digest.data(), digest.size());
    return biwa::WriteFileAtomic(path, image).has_value();
}

bool TestInvalidBss(const std::filesystem::path& path, const std::filesystem::path& temporary) {
    auto image = biwa::ReadFileBytes(path);
    constexpr std::size_t bss_size_field = 0x3c;
    const std::uint32_t short_tail = 0x10;
    if (!image || image->size() < bss_size_field + sizeof(short_tail)) {
        return false;
    }
    std::memcpy(image->data() + bss_size_field, &short_tail, sizeof(short_tail));
    auto program = biwa_nso_program;
    if (!WriteVariant(temporary, *image, program)) {
        return false;
    }
    const auto boot = biwa::runtime::LoadBootImage(temporary, program, kBase);
    if (boot || boot.error().code() != biwa::Errc::kCorrupt ||
        !boot.error().message().contains("zero-fill range")) {
        std::cerr << "The loader should reject MOD0 BSS beyond the header's writable tail\n";
        return false;
    }
    return true;
}

std::size_t FixtureDataOffset(std::span<const std::byte> file) {
    std::uint32_t offset = 0;
    constexpr std::size_t field = 0x30;
    if (file.size() >= field + sizeof(offset)) {
        std::memcpy(&offset, file.data() + field, sizeof(offset));
    }
    return offset;
}

bool TestInterposition(const std::filesystem::path& main, const std::filesystem::path& peer,
                       const std::filesystem::path& temporary) {
    constexpr std::uint64_t peer_base = 0x380000;
    auto main_file = biwa::ReadFileBytes(main);
    auto peer_file = biwa::ReadFileBytes(peer);
    if (!main_file || !peer_file) {
        return false;
    }
    const auto main_data = FixtureDataOffset(*main_file);
    const auto peer_data = FixtureDataOffset(*peer_file);
    const auto main_symbol = main_data + 0x138;
    const auto peer_symbol = peer_data + 0x128;
    if (main_file->size() < main_symbol + 24 || peer_file->size() < peer_data + 0x1a0) {
        return false;
    }
    // Give main an assembly export and make the first peer GOT slot refer to the peer's definition of it.
    constexpr std::uint16_t defined = 1;
    constexpr std::uint64_t main_function = 0xd0;
    constexpr std::uint64_t glob_dat_symbol_one = (UINT64_C(1) << 32) | 1025;
    std::memcpy(main_file->data() + main_symbol + 6, &defined, sizeof(defined));
    std::memcpy(main_file->data() + main_symbol + 8, &main_function, sizeof(main_function));
    std::memcpy(peer_file->data() + peer_data + 0x198, &glob_dat_symbol_one, sizeof(glob_dat_symbol_one));
    const BiwaNsoBlock blocks[] = {{0, [](BiwaCpu* cpu, BiwaNsoContext* ctx) {
        if (!ctx->read(ctx->state, kBase + 0x1010, &cpu->x[0], 8) ||
            !ctx->read(ctx->state, peer_base + 0x1000, &cpu->x[1], 8)) {
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        cpu->pc = cpu->x[30];
        return BIWA_NSO_OK;
    }}};
    auto main_program = biwa_nso_program;
    main_program.blocks = blocks;
    main_program.block_count = 1;
    auto peer_program = biwa_nso_program_peer;
    auto main_variant = temporary;
    main_variant += ".main";
    const std::array companions{biwa::runtime::BootModule{"peer", temporary, peer_base, &peer_program, false}};
    const auto check = [&](std::byte main_info, std::byte peer_info, std::byte peer_visibility,
                           std::uint64_t main_address, std::uint64_t peer_address) {
        (*main_file)[main_symbol + 4] = main_info;
        (*peer_file)[peer_symbol + 4] = peer_info;
        (*peer_file)[peer_symbol + 5] = peer_visibility;
        if (!WriteVariant(main_variant, *main_file, main_program) || !WriteVariant(temporary, *peer_file, peer_program)) {
            return false;
        }
        const auto report = biwa::runtime::BootNso(main_variant, main_program, {
            .base = kBase, .companions = companions, .run_main_initializers = false,
        });
        return report && report->result == BIWA_NSO_OK &&
               report->cpu.x[0] == main_address && report->cpu.x[1] == peer_address;
    };
    constexpr auto main_address = kBase + main_function;
    constexpr auto peer_address = peer_base + 0x40;
    if (!check(std::byte{0x10}, std::byte{0x22}, std::byte{0}, main_address, main_address) ||
        !check(std::byte{0x20}, std::byte{0x12}, std::byte{0}, peer_address, peer_address) ||
        !check(std::byte{0x10}, std::byte{0x22}, std::byte{3}, main_address, peer_address)) {
        std::cerr << "Cross-module relocations must honor strong exports and local protected definitions\n";
        return false;
    }
    return true;
}

bool TestImports(const std::filesystem::path& path, const std::filesystem::path& temporary) {
    constexpr std::uint64_t thunk_base = 0x400000;
    constexpr std::array<BiwaGuestThunk, 2> thunks{nullptr, Tick};
    constexpr biwa::runtime::BootImport binding{"biwa_fixture_tick", 1};
    const biwa::runtime::BootOptions options{
        .base = kBase, .thunk_base = thunk_base, .thunks = thunks, .imports = std::span(&binding, 1),
    };
    auto image = biwa::ReadFileBytes(path);
    // The uncompressed fixture lays out its header, text, rodata, then data. Change the first
    // import's st_info to STB_GLOBAL | STT_FUNC so boot requires a binding.
    if (!image) {
        return false;
    }
    const auto symbol_info = FixtureDataOffset(*image) + 0x13c;
    if (image->size() <= symbol_info) {
        return false;
    }
    (*image)[symbol_info] = std::byte{0x12};
    BiwaNsoProgram program = biwa_nso_program;
    if (!WriteVariant(temporary, *image, program)) {
        return false;
    }

    const auto unbound = biwa::runtime::BootNso(temporary, program, {.base = kBase});
    const auto bound = biwa::runtime::BootNso(temporary, program, options);
    if (unbound || unbound.error().code() != biwa::Errc::kNotFound ||
        !unbound.error().message().contains("biwa_fixture_tick") ||
        !bound || bound->result != BIWA_NSO_SUPERVISOR_CALL || bound->svc != biwa::runtime::kSvcExitProcess ||
        bound->cpu.x[1] != thunk_base + 4 || bound->cpu.x[9] != 43) {
        std::cerr << "A strong import should require an explicit binding and dispatch to its guest slot\n";
        return false;
    }
    constexpr std::array duplicates{binding, binding};
    auto invalid = options;
    invalid.imports = duplicates;
    const auto duplicate = biwa::runtime::BootNso(temporary, program, invalid);
    if (duplicate || duplicate.error().code() != biwa::Errc::kInvalidArgument) {
        std::cerr << "Boot should reject duplicate import bindings\n";
        return false;
    }
    return true;
}

bool TestLinkedModules(const std::filesystem::path& main, const std::filesystem::path& peer,
                       const std::filesystem::path& temporary) {
    constexpr std::uint64_t peer_base = 0x380000;
    std::array companions{biwa::runtime::BootModule{"peer", peer, peer_base, &biwa_nso_program_peer}};
    constexpr biwa::runtime::BootIdentity identity{
        .process_id = UINT64_C(0x111223344), .thread_id = UINT64_C(0x556677889), .thread_handle = 0x40040,
    };
    const biwa::runtime::BootOptions options{
        .base = kBase, .companions = companions, .identity = identity, .settings_language_code = "fr-CA",
    };
    constexpr std::uint64_t language_code = UINT64_C(0x41432d7266);  // fr-CA
    constexpr std::uint64_t english_us = UINT64_C(0x53552d6e65);
    const auto boot = [&](biwa::runtime::BootOptions selected) {
        selected.romfs_image = main;
        return biwa::runtime::BootNso(main, biwa_nso_program, selected);
    };
    const auto linked = boot(options);
    if (!linked || linked->result != BIWA_NSO_SUPERVISOR_CALL || linked->svc != biwa::runtime::kSvcExitProcess ||
        linked->cpu.pc != kBase + 0x88 || linked->cpu.x[1] != peer_base + 0x40 ||
        linked->cpu.x[2] != 0x07060504 || linked->cpu.x[4] != english_us || linked->cpu.x[9] != 1 ||
        linked->cpu.x[13] != peer_base + 0x1000 || linked->cpu.x[14] != kBase + 0x800 ||
        linked->cpu.x[17] != 42 || linked->cpu.x[8] != 0 || linked->initializers_scheduled != 4 ||
        linked->cpu.x[18] != 0x5a || linked->cpu.x[19] != language_code || linked->cpu.x[20] != identity.process_id ||
        linked->cpu.x[21] != identity.thread_id || linked->cpu.x[22] != 0x5a ||
        linked->cpu.x[24] != 0xe401 || linked->cpu.x[25] != identity.thread_handle ||
        linked->cpu.x[23] != options.heap_capacity || linked->cpu.x[27] != options.heap_base ||
        linked->cpu.x[28] != 0x200000 || linked->cpu.x[29] != 5 ||
        linked->initializers_completed != 4 || linked->interpreted_instructions != 9 || !linked->companion_coverage.empty()) {
        std::cerr << "Both compiled NSOs should resolve imports and dispatch at their own guest bases\n";
        return false;
    }

    auto packed_options = options;
    packed_options.contiguous_modules = true;
    const auto packed = boot(packed_options);
    if (!packed || packed->result != linked->result || packed->svc != linked->svc ||
        packed->cpu.x[1] != kBase + 0x2040 || packed->cpu.x[13] != kBase + 0x3000 ||
        packed->initializers_completed != linked->initializers_completed) {
        std::cerr << "Packed companions must relocate and dispatch using their assigned addresses\n";
        return false;
    }

    companions[0].run_initializers = false;
    const auto delegated = boot(options);
    companions[0].run_initializers = true;
    if (!delegated || delegated->result != BIWA_NSO_SUPERVISOR_CALL ||
        delegated->initializers_completed != 1 || delegated->cpu.x[17] != 32) {
        std::cerr << "Disabling companion startup should still permit calls to its exports\n";
        return false;
    }

    auto fallback = biwa_nso_program_peer;
    fallback.blocks = nullptr;
    fallback.block_count = 0;
    companions[0].program = &fallback;
    const auto interpreted = boot(options);
    if (!interpreted || interpreted->result != BIWA_NSO_SUPERVISOR_CALL ||
        interpreted->svc != biwa::runtime::kSvcExitProcess || interpreted->cpu.x[9] != 1 ||
        interpreted->cpu.x[17] != 42 || interpreted->initializers_completed != 4 ||
        interpreted->cpu.x[21] != identity.thread_id || interpreted->cpu.x[22] != 0x5a || interpreted->cpu.x[24] != 0xe401 ||
        interpreted->cpu.x[2] != 0x07060504 || interpreted->cpu.x[4] != english_us ||
        interpreted->cpu.x[19] != language_code ||
        interpreted->cpu.x[28] != 0x200000 || interpreted->cpu.x[29] != 5 ||
        interpreted->interpreted_instructions != 296 || interpreted->coverage != std::vector<std::uint64_t>{0xa0} ||
        interpreted->companion_coverage !=
            decltype(interpreted->companion_coverage){{"peer", {0x40, 0x60, 0x80, 0xa0, 0xc0, 0x12c}}}) {
        std::cerr << "Fallback must execute the companion and record its offsets separately\n";
        return false;
    }

    const std::array<BiwaGuestThunk, 1> thunks{Tick};
    constexpr std::array imports{biwa::runtime::BootImport{"biwa_fixture_tick", 0}};
    auto override = options;
    override.thunk_base = 0x400000;
    override.thunks = thunks;
    override.imports = imports;
    companions[0].program = &biwa_nso_program_peer;
    const auto replaced = boot(override);
    if (!replaced || replaced->result != BIWA_NSO_SUPERVISOR_CALL || replaced->cpu.x[9] != 43 ||
        replaced->cpu.x[1] != override.thunk_base || replaced->cpu.x[17] != 42 ||
        replaced->initializers_completed != 4 || !replaced->companion_coverage.empty()) {
        std::cerr << "An explicit host import must still override an undefined symbol\n";
        return false;
    }

    companions[0].base = kBase + 0x1000;
    const auto overlap = boot(options);
    companions[0].base = peer_base;
    companions[0].path = main;
    const auto unpinned = boot(options);
    if (overlap || overlap.error().code() != biwa::Errc::kInvalidArgument ||
        unpinned || !unpinned.error().message().contains("peer NSO SHA-256 mismatch")) {
        std::cerr << "The loader must reject overlapping or mismatched companion NSOs\n";
        return false;
    }

    auto variant = biwa::ReadFileBytes(peer);
    if (!variant) {
        return false;
    }
    const auto visibility = FixtureDataOffset(*variant) + 0x128 + 5;  // peer export's st_other
    if (variant->size() <= visibility) {
        return false;
    }
    (*variant)[visibility] = std::byte{2};  // STV_HIDDEN
    companions[0].path = temporary;
    companions[0].program = &fallback;
    if (!WriteVariant(temporary, *variant, fallback)) {
        return false;
    }
    const auto hidden = boot(options);
    if (!hidden || hidden->result != BIWA_NSO_SUPERVISOR_CALL || hidden->cpu.x[1] != 0 || hidden->cpu.x[9] != 0) {
        std::cerr << "A hidden symbol must not satisfy the main module's weak import\n";
        return false;
    }

    (*variant)[visibility] = std::byte{0};
    constexpr std::uint32_t store = 0xf90001c9;  // str x9, [x14] into main's read-only data
    std::memcpy(variant->data() + 0x100 + 0x48, &store, sizeof(store));
    if (!WriteVariant(temporary, *variant, fallback)) {
        return false;
    }
    const auto fault = boot(options);
    if (!fault || fault->result != BIWA_NSO_MEMORY_FAULT || fault->cpu.pc != peer_base + 0x48 ||
        fault->fault_address != kBase + 0x800) {
        std::cerr << "A cross-module write must respect the exporting mapping's permissions\n";
        return false;
    }

    constexpr std::uint32_t load = 0xf94001c9;  // restore the original ldr x9, [x14]
    constexpr std::uint32_t different_initial_value = 0xd2800070;  // mov x16, #3 in the first peer's DT_INIT
    std::memcpy(variant->data() + 0x100 + 0x48, &load, sizeof(load));
    std::memcpy(variant->data() + 0x100 + 0x68, &different_initial_value, sizeof(different_initial_value));
    if (!WriteVariant(temporary, *variant, fallback)) {
        return false;
    }
    const std::array ordered{
        companions[0], biwa::runtime::BootModule{"second_peer", peer, peer_base + 0x10000, &biwa_nso_program_peer},
    };
    const auto reverse = boot({.base = kBase, .companions = ordered});
    if (!reverse || reverse->result != BIWA_NSO_SUPERVISOR_CALL ||
        reverse->initializers_completed != 7 || reverse->cpu.x[17] != 44) {
        std::cerr << "The last companion in link order must initialize first, and main must initialize last\n";
        return false;
    }
    return true;
}

bool TestInvalidInitializers(const std::filesystem::path& main, const std::filesystem::path& peer,
                            const std::filesystem::path& temporary) {
    constexpr std::uint64_t peer_base = 0x380000;
    auto descriptor = biwa_nso_program_peer;
    descriptor.blocks = nullptr;
    descriptor.block_count = 0;
    const std::array companions{biwa::runtime::BootModule{"peer", temporary, peer_base, &descriptor}};
    const auto boot = [&] {
        return biwa::runtime::BootNso(main, biwa_nso_program, {.base = kBase, .companions = companions});
    };
    const auto original = biwa::ReadFileBytes(peer);
    if (!original) {
        return false;
    }
    const auto data = FixtureDataOffset(*original);
    if (original->size() < data + 0x200) {
        return false;
    }
    auto variant = *original;
    // Change the first init-array RELATIVE relocation to target writable data.
    constexpr std::int64_t data_target = 0x1000;
    std::memcpy(variant.data() + data + 0x190 + 2 * 24 + 16, &data_target, sizeof(data_target));
    if (!WriteVariant(temporary, variant, descriptor)) {
        return false;
    }
    const auto invalid_target = boot();
    if (invalid_target || invalid_target.error().code() != biwa::Errc::kCorrupt ||
        !invalid_target.error().message().contains("peer+0x11f0 points outside executable code")) {
        std::cerr << "Post-relocation initializer pointers must point to aligned executable code\n";
        return false;
    }

    variant = *original;
    constexpr std::uint64_t incomplete_array_size = 12;
    std::memcpy(variant.data() + data + 0x10 + 10 * 16 + 8, &incomplete_array_size, sizeof(incomplete_array_size));
    if (!WriteVariant(temporary, variant, descriptor)) {
        return false;
    }
    const auto invalid_size = boot();
    if (invalid_size || invalid_size.error().code() != biwa::Errc::kCorrupt ||
        !invalid_size.error().message().contains("DT_INIT_ARRAY table")) {
        std::cerr << "The init array must contain complete 64-bit pointers\n";
        return false;
    }

    variant = *original;
    constexpr std::uint32_t bad_instruction = 0xd4200000;  // brk #0
    std::memcpy(variant.data() + 0x100 + 0x80, &bad_instruction, sizeof(bad_instruction));
    if (!WriteVariant(temporary, variant, descriptor)) {
        return false;
    }
    const auto interrupted = boot();
    if (!interrupted || interrupted->result != BIWA_NSO_UNSUPPORTED_INSTRUCTION ||
        interrupted->initializers_scheduled != 4 || interrupted->initializers_completed != 1 ||
        interrupted->cpu.pc != peer_base + 0x80 || interrupted->cpu.x[17] != 0) {
        std::cerr << "An initializer failure must stop startup at the guest PC before main runs\n";
        return false;
    }
    return true;
}

constexpr std::uint64_t kTestHeap = 0x600000;
constexpr std::uint64_t kTestStackSize = 0x20000;
constexpr std::uint64_t kHeapChunk = 0x200000;
constexpr std::uint64_t kTestProgramId = UINT64_C(0x0100123456789000);
constexpr std::uint64_t kAddressLimit = UINT64_C(1) << 39;

struct QueryOutput {
    std::uint64_t address;
    std::uint64_t size;
    std::array<std::uint32_t, 6> fields;  // Type, attributes, permissions, reference counts, padding.
};
static_assert(sizeof(QueryOutput) == 0x28);

BiwaNsoResult WalkPackedImages(BiwaCpu* cpu, BiwaNsoContext* context) {
    using biwa::runtime::GuestMemoryType;
    if (context->base != kBase || cpu->pc != kBase || cpu->x[1] != biwa::runtime::kMainThreadHandle ||
        biwa_nso_svc(cpu, context, 0x25) != BIWA_NSO_OK || cpu->x[0] != 0 || cpu->x[1] != 123) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    constexpr auto end = kBase + 0xa000;
    unsigned code_regions = 0;
    for (auto address = kBase; address <= end;) {
        QueryOutput info{};
        cpu->x[0] = cpu->tpidrro_el0;
        cpu->x[2] = address;
        if (biwa_nso_svc(cpu, context, 6) != BIWA_NSO_OK || cpu->x[0] != 0 ||
            !context->read(context->state, cpu->tpidrro_el0, &info, sizeof(info)) ||
            info.address != address || info.size == 0) {
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        if (address == end) {
            if (info.fields[0] != static_cast<unsigned>(GuestMemoryType::kUnmapped)) {
                return BIWA_NSO_HOST_CALLBACK_FAILED;
            }
            break;
        }
        if (info.fields[0] == static_cast<unsigned>(GuestMemoryType::kUnmapped) || info.size > end - address) {
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        if ((address - kBase) % 0x2000 == 0) {
            if (info.fields[0] != static_cast<unsigned>(GuestMemoryType::kCode) || info.fields[2] != 5) {
                return BIWA_NSO_HOST_CALLBACK_FAILED;
            }
            ++code_regions;
        }
        address += info.size;
    }
    std::uint64_t relr = 0;
    if (code_regions != 5 || !context->read(context->state, kBase + 0x3008, &relr, sizeof(relr)) || relr != 0x808) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    cpu->pc = cpu->x[30];
    return BIWA_NSO_OK;
}

bool TestRtld(const std::filesystem::path& main, const std::filesystem::path& peer) {
    const BiwaNsoBlock rtld_entry{.offset = 0, .run = WalkPackedImages};
    auto rtld = biwa_nso_program_peer;
    rtld.entry = rtld_entry.offset;
    rtld.blocks = &rtld_entry;
    rtld.block_count = 1;
    using biwa::runtime::BootModule;
    const std::array companions{
        BootModule{"sdk", peer, 0, &biwa_nso_program_peer},
        BootModule{"subsdk0", peer, 0, &biwa_nso_program_peer},
        BootModule{"rtld", peer, 0, &rtld},
        BootModule{"subsdk1", peer, 0, &biwa_nso_program_peer},
    };
    std::ostringstream trace;
    biwa::runtime::BootOptions options{
        .base = kBase, .companions = companions, .boot_rtld = true,
        .identity = {.thread_id = 123, .thread_handle = biwa::runtime::kMainThreadHandle},
        .trace_output = &trace,
    };
    const auto report = biwa::runtime::BootNso(main, biwa_nso_program, options);
    options.identity.thread_handle = 0;
    if (!report || report->result != BIWA_NSO_OK || report->initializers_scheduled != 0 ||
        biwa::runtime::BootNso(main, biwa_nso_program, options)) {
        std::cerr << "rtld must enter with a real thread handle and a gap-free, unrelocated image group\n";
        return false;
    }
    const auto first = nlohmann::json::parse(trace.str().substr(0, trace.str().find('\n')));
    if (first.at("event") != "module_entry" || first.at("site").at("module") != "rtld") {
        std::cerr << "The startup trace must begin at the guest loader\n";
        return false;
    }
    return true;
}

bool TestStopTrace(const std::filesystem::path& main, const std::filesystem::path& peer,
                   const std::filesystem::path& temporary) {
    auto image = biwa::ReadFileBytes(peer);
    auto sdk = biwa_nso_program_peer;
    sdk.blocks = nullptr;
    sdk.block_count = 0;
    // The main fixture calls the SDK export. The export saves a frame and calls a leaf containing the SVC.
    constexpr std::array code{0xa9bf7bfdu, 0x910003fdu, 0x94000002u, 0xd65f03c0u, 0xd4000681u};
    if (!image || image->size() < 0x140 + sizeof(code)) {
        return false;
    }
    std::memcpy(image->data() + 0x140, code.data(), sizeof(code));
    if (!WriteVariant(temporary, *image, sdk)) {
        return false;
    }
    std::ostringstream trace, diagnostics;
    const std::array companions{biwa::runtime::BootModule{"sdk", temporary, 0x380000, &sdk, false}};
    const auto report = biwa::runtime::BootNso(main, biwa_nso_program, {
        .base = kBase, .companions = companions,
        .diagnostic_output = &diagnostics, .trace_output = &trace,
    });
    if (!report || report->result != BIWA_NSO_SUPERVISOR_CALL || report->svc != 0x34 ||
        report->cpu.pc != 0x380054 || !diagnostics.str().contains("sdk+0x50 (biwa_fixture_tick+0x10)") ||
        !diagnostics.str().contains("#2 main+0x80")) {
        std::cerr << "The stop must identify the SVC instruction and its cross-module callers\n" << diagnostics.str();
        return false;
    }
    std::istringstream events(trace.str());
    for (std::string line; std::getline(events, line);) {
        const auto event = nlohmann::json::parse(line);
        if (event.value("issue", "") == "unimplemented_svc") {
            return event.at("svc") == 0x34 && event.at("name") == "WaitForAddress" &&
                   event.at("site").at("offset") == "0x50" && event.at("backtrace").size() == 3 &&
                   event.at("backtrace")[2].at("module") == "main";
        }
    }
    return false;
}

BiwaNsoResult ExerciseMemorySvcs(BiwaCpu* cpu, BiwaNsoContext* context) {
    QueryOutput info{};
    const auto output = cpu->tpidrro_el0;
    const auto resize = [&](std::uint64_t size, std::uint64_t expected_result) {
        cpu->x[1] = size;
        return biwa_nso_svc(cpu, context, 1) == BIWA_NSO_OK && context->svc == 0 &&
               cpu->x[0] == expected_result && cpu->x[1] == (expected_result == 0 ? kTestHeap : 0);
    };
    const auto query = [&](std::uint64_t address, std::uint64_t destination, std::uint64_t expected_result) {
        cpu->x[0] = destination;
        cpu->x[2] = address;
        return biwa_nso_svc(cpu, context, 6) == BIWA_NSO_OK && context->svc == 0 &&
               cpu->x[0] == expected_result && cpu->x[1] == 0;
    };
    const auto inspect = [&](std::uint64_t address) {
        return query(address, output, 0) && context->read(context->state, output, &info, sizeof(info));
    };
    constexpr auto process = biwa::runtime::kCurrentProcessHandle;
    const auto get_info = [&](std::uint64_t type, std::uint64_t handle, std::uint64_t subtype, std::uint64_t result) {
        cpu->x[0] = UINT64_MAX;  // No output pointer is used by the raw SVC.
        cpu->x[1] = type;
        cpu->x[2] = handle;
        cpu->x[3] = subtype;
        return biwa_nso_svc(cpu, context, 0x29) == BIWA_NSO_OK && context->svc == 0 && cpu->x[0] == result &&
               (result == 0 || cpu->x[1] == 0);
    };
    const auto check_info = [&](std::uint64_t type, std::uint64_t value) {
        return get_info(type, process, 0, 0) && cpu->x[1] == value;
    };
    if (!get_info(7, process, 0, 0) || cpu->x[1] < 0x11000) {
        std::cerr << "GetInfo must include startup mappings in used memory\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const auto initial_used = cpu->x[1];
    const auto total = initial_used + 2 * kHeapChunk;
    if (!check_info(0, 0x7) || !check_info(2, 0) || !check_info(3, 0) ||
        !check_info(4, kTestHeap) || !check_info(5, 2 * kHeapChunk) ||
        !check_info(6, total) || !check_info(12, 0) || !check_info(13, kAddressLimit) ||
        !check_info(14, cpu->sp - UINT64_C(0x80000000)) || !check_info(15, UINT64_C(0x80000000)) || !check_info(16, 0) ||
        !check_info(18, kTestProgramId) ||
        !check_info(21, total) || !check_info(22, initial_used) || !check_info(28, 0) ||
        !get_info(UINT64_C(0xffffffff00000005), UINT64_C(0x12345678ffff8001), 0, 0) ||
        cpu->x[1] != 2 * kHeapChunk ||
        !get_info(5, biwa::runtime::kCurrentThreadHandle, 0, 0xe401) ||
        !get_info(5, 0, UINT64_C(1) << 32, 0xe801) || !get_info(0xffffffff, 0, 1, 0xf001)) {
        std::cerr << "GetInfo must report the boot layout and return Horizon errors for invalid requests\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    for (std::uint64_t index = 0; index < 4; ++index) {
        if (!get_info(11, 0, index, 0)) {
            std::cerr << "GetInfo must supply the process entropy words\n";
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        const auto value = cpu->x[1];
        if (!get_info(11, 0, index, 0) || cpu->x[1] != value) {
            std::cerr << "GetInfo must keep the process entropy stable during a boot\n";
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
    }
    if (!get_info(11, process, 0, 0xe401) || !get_info(11, 0, 4, 0xe801)) {
        std::cerr << "GetInfo must validate the entropy handle and index\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    cpu->x[0] = 0x4400000000;
    cpu->x[1] = 4096;
    if (biwa_nso_svc(cpu, context, 0x2c) != BIWA_NSO_OK || cpu->x[0] != 0xfa01) {
        std::cerr << "Physical memory mapping must require a system resource reservation\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }

    if (!resize(kHeapChunk - 1, 0xca01) || !resize(UINT64_C(0x100200000), 0xca01) ||
        !inspect(kTestHeap) || info.fields[0] != 0 ||
        !resize(kHeapChunk, 0) || !inspect(kTestHeap + 8) || info.address != kTestHeap || info.size != kHeapChunk ||
        info.fields != std::array<std::uint32_t, 6>{5, 0, 3, 0, 0, 0} ||
        !check_info(7, initial_used + kHeapChunk) || !check_info(6, total)) {
        std::cerr << "SetHeapSize and QueryMemory should use the Horizon size and output ABI\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }

    constexpr std::uint64_t value = UINT64_C(0x123456789abcdef0);
    constexpr auto upper = kTestHeap + kHeapChunk;
    std::uint64_t observed = 0;
    if (!context->write(context->state, kTestHeap, &value, sizeof(value)) ||
        !resize(2 * kHeapChunk, 0) ||
        !context->read(context->state, kTestHeap, &observed, sizeof(observed)) || observed != value ||
        !context->write(context->state, upper, &value, sizeof(value)) ||
        !context->read_exclusive(context->state, upper, &observed, sizeof(observed)) ||
        !resize(3 * kHeapChunk, 0xd001) || !inspect(upper) || info.size != 2 * kHeapChunk ||
        !check_info(22, total) || !resize(kHeapChunk, 0) || !inspect(upper) || info.address != upper ||
        info.fields[0] != 0 || !check_info(22, initial_used + kHeapChunk) ||
        context->read(context->state, upper, &observed, sizeof(observed)) ||
        !resize(2 * kHeapChunk, 0) ||
        !context->read(context->state, upper, &observed, sizeof(observed)) || observed != 0) {
        std::cerr << "Heap resizing should preserve retained bytes and zero regrown bytes\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    bool stored = true;
    if (!context->write_exclusive(context->state, upper, &value, sizeof(value), &stored) || stored ||
        !resize(0, 0) || !inspect(kTestHeap) || info.fields[0] != 0 || !check_info(7, initial_used) ||
        context->probe(context->state, kTestHeap, 1, false)) {
        std::cerr << "Releasing heap memory must invalidate removed reservations and permissions\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }

    constexpr std::uint64_t page = 4096;
    const auto stack = cpu->sp - UINT64_C(0x80000000) + page;
    const auto source = kTestHeap + kHeapChunk + page;
    const auto alias = [&](std::uint16_t svc, std::uint64_t dest, std::uint64_t from, std::uint64_t size,
                           std::uint32_t result) {
        cpu->x[0] = dest;
        cpu->x[1] = from;
        cpu->x[2] = size;
        return biwa_nso_svc(cpu, context, svc) == BIWA_NSO_OK && cpu->x[0] == result;
    };
    const auto load = [&](std::uint64_t address, std::uint64_t expected) {
        return BIWA_MEM_LOAD(context, address, &observed, sizeof(observed)) && observed == expected;
    };
    constexpr std::uint64_t updated = 2;
    if (!resize(2 * kHeapChunk, 0) || !BIWA_MEM_STORE(context, source, &value, sizeof(value)) || !load(source, value) ||
        !alias(4, stack + 1, source, page, 0xcc01) || !alias(4, stack, source, 0, 0xca01) ||
        !alias(4, 0x800000, source, page, 0xdc01) || !alias(4, stack, context->base, page, 0xd401) ||
        !alias(4, stack, source, page, 0) || !inspect(source) || info.address != source || info.size != page ||
        info.fields != std::array<std::uint32_t, 6>{5, 1, 0, 0, 0, 0} || !load(source - 8, 0) ||
        BIWA_MEM_LOAD(context, source, &observed, sizeof(observed)) ||
        BIWA_MEM_STORE(context, source, &updated, sizeof(updated)) ||
        BIWA_MEM_LOAD(context, source - 4, &observed, sizeof(observed)) ||
        !inspect(stack) || info.fields != std::array<std::uint32_t, 6>{0xb, 0, 3, 0, 0, 0} ||
        !load(stack, value) || !check_info(7, total) || !resize(kHeapChunk, 0xd001) ||
        !alias(4, stack + page, source, page, 0xd401) || !alias(5, stack, source + page, page, 0xd401) ||
        !BIWA_MEM_STORE(context, stack, &updated, sizeof(updated)) || !alias(5, stack, source, page, 0) ||
        !load(source, updated) || !inspect(stack) || info.fields[0] != 0 ||
        BIWA_MEM_LOAD(context, stack, &observed, sizeof(observed)) || !resize(0, 0)) {
        std::cerr << "Stack aliasing must borrow, guard, and restore the original pages\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }

    const auto tail = output + 0xe00 - sizeof(value);
    if (!inspect(output) || info.address != output - 0x200 || info.size != 4096 ||
        info.fields != std::array<std::uint32_t, 6>{0xc, 0, 3, 0, 0, 0} ||
        !inspect(cpu->sp - 1) || info.address != cpu->sp - kTestStackSize || info.size != kTestStackSize ||
        info.fields != std::array<std::uint32_t, 6>{0xb, 0, 3, 0, 0, 0} ||
        !inspect(context->base) || info.address != context->base ||
        info.fields != std::array<std::uint32_t, 6>{3, 0, 5, 0, 0, 0} ||
        !inspect(kAddressLimit - 1) || info.address + info.size != kAddressLimit || info.fields[0] != 0 ||
        !inspect(kAddressLimit) || info.address != kAddressLimit || info.size != std::uint64_t{0} - kAddressLimit ||
        info.fields != std::array<std::uint32_t, 6>{0x10, 0, 0, 0, 0, 0} ||
        !query(output, context->base, 0xe601) ||
        !context->write(context->state, tail, &value, sizeof(value)) ||
        !query(output, tail, 0xe601) ||
        !context->read(context->state, tail, &observed, sizeof(observed)) || observed != value) {
        std::cerr << "QueryMemory must report permissions and reject unwritable output atomically\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
}

BiwaNsoResult ExercisePhysicalMemory(BiwaCpu* cpu, BiwaNsoContext* context) {
    constexpr std::uint64_t page = 4096;
    constexpr auto heap_capacity = 3 * kHeapChunk;
    constexpr std::uint64_t value = 0x123456789abcdef0;
    const auto info = [&](std::uint32_t type) {
        cpu->x[1] = type;
        cpu->x[2] = biwa::runtime::kCurrentProcessHandle;
        cpu->x[3] = 0;
        return biwa_nso_svc(cpu, context, 0x29) == BIWA_NSO_OK && cpu->x[0] == 0 ? cpu->x[1] : UINT64_MAX;
    };
    const auto base = info(2);
    const auto capacity = info(3);
    const auto initial = info(22);
    const auto physical = [&](std::uint16_t svc, std::uint64_t address, std::uint64_t size, std::uint32_t result = 0) {
        cpu->x[0] = address;
        cpu->x[1] = size;
        return biwa_nso_svc(cpu, context, svc) == BIWA_NSO_OK && cpu->x[0] == result;
    };
    const auto query = [&](std::uint64_t address, std::array<std::uint32_t, 6> fields) {
        const auto output = cpu->tpidrro_el0;
        QueryOutput mapping{};
        cpu->x[0] = output;
        cpu->x[2] = address;
        return biwa_nso_svc(cpu, context, 6) == BIWA_NSO_OK && cpu->x[0] == 0 &&
               context->read(context->state, output, &mapping, sizeof(mapping)) && mapping.fields == fields;
    };
    constexpr std::uint16_t map = 0x2c;
    constexpr std::uint16_t unmap = 0x2d;
    std::uint64_t loaded = 0;
    const auto load = [&](std::uint64_t address, std::uint64_t expected) {
        return BIWA_MEM_LOAD(context, address, &loaded, sizeof(loaded)) && loaded == expected;
    };
    const auto total = initial + heap_capacity + page;
    if (base == 0 || capacity <= heap_capacity || info(16) != page || info(17) != 0 ||
        info(5) != heap_capacity || info(6) != total || info(7) != initial + page ||
        !physical(map, base + 1, page, 0xcc01) || !physical(map, base, 0, 0xca01) ||
        !physical(map, base + capacity - page, 2 * page, 0xdc01) ||
        !physical(map, base, heap_capacity + page, 0x10801) ||
        !query(base, {}) || !physical(map, base, 3 * page) || !physical(map, base + 3 * page, page) ||
        !query(base, {5, 0, 3, 0, 0, 0}) || info(22) != initial + 4 * page) {
        std::cerr << "Alias memory must validate ranges, report its budget and expose only committed pages\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const auto crossing = base + 3 * page - 4;
    const auto stack = info(14) + page;
    const auto loan = [&](std::uint16_t svc, std::uint64_t dest, std::uint64_t from, std::uint32_t result) {
        cpu->x[0] = dest;
        cpu->x[1] = from;
        cpu->x[2] = 2 * page;
        return biwa_nso_svc(cpu, context, svc) == BIWA_NSO_OK && cpu->x[0] == result;
    };
    const auto cache = [&](std::uint64_t address, std::size_t size, unsigned attrs, std::uint32_t result = 0) {
        cpu->x[0] = address;
        cpu->x[1] = size;
        cpu->x[2] = 8;
        cpu->x[3] = attrs;
        return biwa_nso_svc(cpu, context, 3) == BIWA_NSO_OK && cpu->x[0] == result;
    };
    if (!cache(base + page, 3 * page, 8) || !query(base, {5, 0, 3, 0, 0, 0}) ||
        !query(base + 3 * page, {5, 8, 3, 0, 0, 0}) || !cache(base + 2 * page, page, 0) ||
        !query(base + page, {5, 8, 3, 0, 0, 0}) || !query(base + 2 * page, {5, 0, 3, 0, 0, 0}) ||
        !cache(base + 3 * page, 2 * page, 0, 0xd401) || !query(base + 3 * page, {5, 8, 3, 0, 0, 0}) ||
        !BIWA_MEM_STORE(context, crossing, &value, sizeof(value)) || !load(crossing, value) ||
        !loan(4, stack, base + 2 * page, 0xd401) || !cache(base + 3 * page, page, 0)) {
        std::cerr << "Uncached ranges must preserve permissions, content and neighboring pages\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    constexpr auto changed = ~value;
    if (!BIWA_MEM_STORE(context, crossing, &value, sizeof(value)) ||
        !loan(4, stack, base + 3 * page, 0xd401) || !load(crossing, value) ||
        !loan(4, stack, base + 2 * page, 0) || !load(stack + page - 4, value) ||
        !query(base + 3 * page, {5, 1, 0, 0, 0, 0}) || info(22) != initial + 4 * page ||
        BIWA_MEM_LOAD(context, crossing, &loaded, sizeof(loaded)) ||
        !cache(base + 3 * page, page, 8, 0xd401) || !cache(base + page, page, 0) ||
        !loan(4, stack + 2 * page, base + page, 0xd401) || !cache(base + page, page, 8) ||
        !physical(unmap, base + 3 * page, page, 0xd401) ||
        !BIWA_MEM_STORE(context, stack + page - 4, &changed, sizeof(changed)) ||
        !loan(5, stack, base + 2 * page, 0) || !load(crossing, changed) || !query(stack, {})) {
        std::cerr << "A thread stack must borrow and restore bytes across adjacent physical mappings\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    bool stored = true;
    if (!BIWA_MEM_STORE(context, crossing, &value, sizeof(value)) || !load(crossing, value) ||
        !BIWA_MEM_STORE(context, base + page, &value, sizeof(value)) ||
        !context->read_exclusive(context->state, base + page, &loaded, sizeof(loaded)) ||
        !physical(map, base + page, 3 * page) || !load(base + page, value) ||
        !physical(unmap, base + page, page) || !physical(unmap, base + page, page) ||
        !query(base + page, {}) || info(22) != initial + 3 * page ||
        BIWA_MEM_LOAD(context, base + page, &loaded, sizeof(loaded)) ||
        !physical(map, base + page, page) || !query(base + page, {5, 0, 3, 0, 0, 0}) ||
        !load(base + page, 0) || !load(crossing, value) ||
        !context->write_exclusive(context->state, base + page, &value, sizeof(value), &stored) || stored ||
        !physical(unmap, base, 4 * page) || info(22) != initial || !query(base, {})) {
        std::cerr << "Physical unmapping must retain neighboring bytes, invalidate access and zero remapped pages\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const auto resize = [&](std::uint64_t size, std::uint32_t result = 0) {
        cpu->x[1] = size;
        return biwa_nso_svc(cpu, context, 1) == BIWA_NSO_OK && cpu->x[0] == result &&
               cpu->x[1] == (result == 0 ? kTestHeap : 0);
    };
    if (!resize(kHeapChunk) || !cache(kTestHeap, page, 8) || !query(kTestHeap, {5, 8, 3, 0, 0, 0}) ||
        !resize(0) || !resize(kHeapChunk) || !query(kTestHeap, {5, 0, 3, 0, 0, 0}) ||
        !physical(map, base, page) ||
        !BIWA_MEM_STORE(context, kTestHeap, &value, sizeof(value)) ||
        !resize(2 * kHeapChunk) || !load(kTestHeap, value) || !load(kTestHeap + kHeapChunk, 0) ||
        !resize(heap_capacity, 0xd001) || !query(kTestHeap + 2 * kHeapChunk, {}) ||
        info(5) != heap_capacity || info(6) != total || info(7) != initial + 2 * kHeapChunk + 2 * page ||
        !physical(unmap, base, page) || !resize(heap_capacity) || !load(kTestHeap + 2 * kHeapChunk, 0) ||
        info(5) != heap_capacity || info(6) != total || info(7) != total) {
        std::cerr << "The startup heap must grow against the shared backing budget without changing the reported capacity\n";
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
}

bool TestMemorySvcs(const std::filesystem::path& path) {
    const BiwaNsoBlock blocks[] = {{0, ExerciseMemorySvcs}};
    const BiwaNsoBlock physical_blocks[] = {{0, ExercisePhysicalMemory}};
    auto program = biwa_nso_program;
    program.blocks = blocks;
    program.block_count = 1;
    for (const bool fastmem : {false, true}) {
        program.blocks = blocks;
        const auto boot = biwa::runtime::BootNso(path, program, {
            .base = kBase, .stack_size = kTestStackSize, .run_main_initializers = false,
            .identity = {.program_id = kTestProgramId},
            .heap_base = kTestHeap, .heap_capacity = 2 * kHeapChunk, .fastmem = fastmem,
        });
        if (!boot || boot->result != BIWA_NSO_SUPERVISOR_CALL || boot->svc != biwa::runtime::kSvcExitProcess) {
            std::cerr << "The memory SVC sequence must reach ExitProcess with Fastmem " << fastmem << '\n';
            return false;
        }
        program.blocks = physical_blocks;
        const auto physical = biwa::runtime::BootNso(path, program, {
            .base = kBase, .stack_size = kTestStackSize, .run_main_initializers = false,
            .heap_base = kTestHeap, .heap_capacity = 3 * kHeapChunk, .system_resource_size = 4096, .fastmem = fastmem,
        });
        if (!physical || physical->result != BIWA_NSO_SUPERVISOR_CALL || physical->svc != biwa::runtime::kSvcExitProcess) {
            std::cerr << "The physical memory SVC sequence must reach ExitProcess with Fastmem " << fastmem << '\n';
            return false;
        }
    }
    program.blocks = blocks;

    const auto overlapping = biwa::runtime::BootNso(path, program, {
        .base = kTestHeap, .run_main_initializers = false, .heap_base = kTestHeap, .heap_capacity = kHeapChunk,
    });
    if (overlapping || !overlapping.error().message().contains("cannot reserve")) {
        std::cerr << "The heap reservation must not overlap loaded NSO memory\n";
        return false;
    }
    if (biwa::runtime::BootNso(path, program, {.base = kAddressLimit - 0x1000}) ||
        biwa::runtime::BootNso(path, program, {.stack_size = 4097}) ||
        biwa::runtime::BootNso(path, program, {.heap_base = kAddressLimit - kHeapChunk, .heap_capacity = 2 * kHeapChunk})) {
        std::cerr << "Boot must reject NSO and heap ranges that cross the reported address space boundary\n";
        return false;
    }
    return true;
}

constexpr std::size_t kDebugMessageSize = 4101;

BiwaNsoResult ExerciseDebugString(BiwaCpu* cpu, BiwaNsoContext* context) {
    const auto print = [&](std::uint64_t address, std::uint64_t length, std::uint64_t result) {
        cpu->x[0] = address;
        cpu->x[1] = length;
        return biwa_nso_svc(cpu, context, 0x27) == BIWA_NSO_OK && context->svc == 0 && cpu->x[0] == result;
    };
    std::array<char, kDebugMessageSize> message{};
    message.front() = 'B';
    message.back() = '\n';
    const auto address = cpu->sp - message.size();
    if (!context->write(context->state, address, message.data(), message.size()) ||
        !print(address, message.size() + 1, 0xe601) ||
        !print(UINT64_MAX, 2, 0xd401) || !print(UINT64_MAX, 0, 0) ||
        !print(address, message.size(), 0)) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
}

bool TestDebugString(const std::filesystem::path& path) {
    const BiwaNsoBlock blocks[] = {{0, ExerciseDebugString}};
    auto program = biwa_nso_program;
    program.blocks = blocks;
    program.block_count = 1;
    std::ostringstream output;
    const auto boot = biwa::runtime::BootNso(path, program, {
        .base = kBase, .run_main_initializers = false, .debug_output = &output,
    });
    std::string expected(kDebugMessageSize, '\0');
    expected.front() = 'B';
    expected.back() = '\n';
    if (!boot || boot->svc != biwa::runtime::kSvcExitProcess || output.str() != expected) {
        std::cerr << "OutputDebugString must validate the entire range and write exactly the requested bytes\n";
        return false;
    }
    return true;
}

bool TestFailedFallback(const std::filesystem::path& path, const std::filesystem::path& temporary) {
    auto image = biwa::ReadFileBytes(path);
    constexpr std::size_t kFileOffset = 0x100 + 0xa0;  // .text offset plus the missed entry
    if (!image || image->size() < kFileOffset + 4) {
        std::cerr << "Unable to read the synthetic NSO for the fallback test\n";
        return false;
    }
    struct Case {
        std::uint32_t word;
        BiwaNsoResult result;
        std::uint64_t fault;
    };
    constexpr Case cases[] = {
        {0xf9400004, BIWA_NSO_MEMORY_FAULT, 40},  // ldr x4, [x0]
        {0xf8408404, BIWA_NSO_MEMORY_FAULT, 40},  // ldr x4, [x0], #8
        {0x4cdfa001, BIWA_NSO_MEMORY_FAULT, 40},  // ld1 {v1.16b, v2.16b}, [x0], #32
        {0x4c404044, BIWA_NSO_UNSUPPORTED_INSTRUCTION, 0},  // ld3 {v4.16b-v6.16b}, [x2]
    };
    for (const auto& [word, result, fault] : cases) {
        std::memcpy(image->data() + kFileOffset, &word, sizeof(word));
        BiwaNsoProgram variant = biwa_nso_program;
        if (!WriteVariant(temporary, *image, variant)) {
            std::cerr << "Unable to write the synthetic fallback test input\n";
            return false;
        }

        const auto report = biwa::runtime::BootNso(temporary, variant, {.base = kBase});
        if (!report || report->result != result || report->cpu.pc != kBase + 0xa0 || report->cpu.x[0] != 40 ||
            report->fault_address != fault || !report->coverage.empty()) {
            std::cerr << "Fallback must leave writeback pending on a fault and decline unported SIMD memory forms\n";
            return false;
        }
    }
    // The guest movie decoder uses HINT #20 (CSDB). Execute precisely
    // that instruction and keep the adjacent unimplemented hint fail-fast.
    constexpr std::array<std::uint32_t, 2> hints{0xd503229f, 0xd50322bf};
    if (image->size() < kFileOffset + sizeof(hints)) return false;
    std::memcpy(image->data() + kFileOffset, hints.data(), sizeof(hints));
    BiwaNsoProgram variant = biwa_nso_program;
    if (!WriteVariant(temporary, *image, variant)) return false;
    const auto report = biwa::runtime::BootNso(temporary, variant, {.base = kBase});
    if (!report || report->result != BIWA_NSO_UNSUPPORTED_INSTRUCTION ||
        report->cpu.pc != kBase + 0xa4 || report->cpu.x[0] != 40) {
        std::cerr << "CSDB must advance the fallback PC without accepting unrelated hints\n";
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        return 1;
    }
    return TestFallbackGaps() && TestPermissions() && TestPairFaults() && TestExclusives() && TestImage(argv[1]) && TestBoot(argv[1]) &&
           TestMemorySvcs(argv[1]) && TestDebugString(argv[1]) &&
           TestInvalidBss(argv[1], argv[3]) && TestImports(argv[1], argv[3]) &&
           TestInterposition(argv[1], argv[2], argv[3]) &&
           TestLinkedModules(argv[1], argv[2], argv[3]) && TestRtld(argv[1], argv[2]) &&
           TestStopTrace(argv[1], argv[2], argv[3]) &&
           TestInvalidInitializers(argv[1], argv[2], argv[3]) &&
           TestFailedFallback(argv[1], argv[3]) ? 0 : 1;
}
