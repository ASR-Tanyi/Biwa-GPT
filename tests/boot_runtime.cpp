// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <span>
#include <vector>

#include "biwa/core/file.h"
#include "biwa/core/sha256.h"
#include "biwa/runtime/boot.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

using biwa::runtime::GuestAccess;
using biwa::runtime::GuestMemory;

constexpr std::uint64_t kBase = 0x240000;
constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;

bool ReadGuest(void* state, std::uint64_t address, void* dest, std::size_t size) {
    return static_cast<GuestMemory*>(state)->Read(address, {static_cast<std::byte*>(dest), size});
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
    return true;
}

bool TestImage(const std::filesystem::path& path) {
    auto image = biwa::runtime::LoadBootImage(path, biwa_nso_program, kBase);
    if (!image) {
        std::cerr << image.error() << '\n';
        return false;
    }
    std::array<std::uint64_t, 2> words;
    std::uint64_t bss = 1;
    std::uint32_t instruction = 0;
    const std::array write_data{std::byte{0x01}};
    if (!image->Read(kBase + 0x1000, std::as_writable_bytes(std::span(words))) ||
        words != std::array<std::uint64_t, 2>{kBase + 0x800, kBase + 0x808} ||
        !image->Read(kBase + 0x1180, std::as_writable_bytes(std::span(&bss, 1))) || bss != 0 ||
        image->Read(kBase + 0x600, std::as_writable_bytes(std::span(&bss, 1))) ||
        image->Write(kBase, write_data) || image->Write(kBase + 0x800, write_data) ||
        !image->Fetch(kBase, instruction) || instruction != 0x14000010 ||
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
    const auto result = biwa_nso_execute(&biwa_nso_program, &cpu, &context, UINT64_MAX - 3, 20);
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
        normal->cpu.pc != kBase + 0x7c || normal->cpu.x[0] != 42 || normal->cpu.x[2] != kBase + 0x1000 ||
        normal->interpreted_instructions != 3 || normal->coverage != std::vector<std::uint64_t>{0xa0}) {
        std::cerr << "Relocating the boot fixture should preserve calls, memory loads, coverage, and the SVC\n";
        return false;
    }
    const std::array<BiwaGuestThunk, 1> slots{nullptr};
    if (biwa::runtime::BootNso(path, biwa_nso_program,
                                {.base = kBase, .thunk_base = kBase + 0x1000, .thunks = slots})) {
        std::cerr << "Guest thunk slots must not overlap a mapped NSO segment\n";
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

bool TestFailedFallback(const std::filesystem::path& path, const std::filesystem::path& temporary) {
    auto image = biwa::ReadFileBytes(path);
    constexpr std::size_t kFileOffset = 0x100 + 0xa0;  // .text offset plus the missed entry
    if (!image || image->size() < kFileOffset + 4) {
        std::cerr << "Unable to read the synthetic NSO for the fallback test\n";
        return false;
    }
    constexpr std::array words{0xf9400004u, 0xf8408444u};  // ldr x4,[x0] and ldr x4,[x2],#8
    for (const auto word : words) {
        std::memcpy(image->data() + kFileOffset, &word, sizeof(word));
        BiwaNsoProgram variant = biwa_nso_program;
        const auto digest = biwa::Sha256Of(*image);
        std::memcpy(variant.sha256, digest.data(), digest.size());
        if (!biwa::WriteFileAtomic(temporary, *image)) {
            std::cerr << "Unable to write the synthetic fallback test input\n";
            return false;
        }

        const auto report = biwa::runtime::BootNso(temporary, variant, {.base = kBase});
        const bool checked_load = word == words.front();
        const auto expected = checked_load ? BIWA_NSO_MEMORY_FAULT : BIWA_NSO_UNSUPPORTED_INSTRUCTION;
        if (!report || report->result != expected || report->cpu.pc != kBase + 0xa0 ||
            report->fault_address != (checked_load ? 40u : 0u) || !report->coverage.empty()) {
            std::cerr << "Fallback must stop at unmapped accesses and decline unported memory forms\n";
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        return 1;
    }
    return TestPermissions() && TestImage(argv[1]) && TestBoot(argv[1]) && TestFailedFallback(argv[1], argv[2]) ? 0 : 1;
}
