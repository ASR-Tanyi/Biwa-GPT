// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <iostream>
#include <span>

#include "biwa/a64/interpreter.h"
#include "biwa/runtime/mem_access.h"
#include "biwa/runtime/memory.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace {

using biwa::runtime::GuestAccess;
using biwa::runtime::GuestMemory;
using biwa::runtime::GuestMemoryType;
using biwa::runtime::GuestProtectionResult;

constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;
constexpr std::uint64_t kPage = 4096;
constexpr std::uint64_t kData = 2 * kPage;
constexpr std::uint64_t kHeap = 9 * kPage;

struct Accesses {
    GuestMemory memory{16 * kPage};
    unsigned lookups = 0;

    BiwaNsoContext Context() {
        return {
            .state = this,
            .fastmem = memory.Fastmem(),
            .resolve_fastmem = [](void* state, std::uint64_t address, std::size_t size, bool writable) {
                auto& self = *static_cast<Accesses*>(state);
                ++self.lookups;
                return self.memory.CacheFastmem(address, size, writable);
            },
        };
    }
};

bool TestFastmem() {
    Accesses access;
    auto& memory = access.memory;
    if (!memory.ReserveFastmem() || !memory.Map(kData, 2 * kPage, kReadWrite, {}, GuestMemoryType::kCodeData) ||
        !memory.Map(kData + 2 * kPage, kPage, GuestAccess::kRead, {}, GuestMemoryType::kShared) ||
        !memory.ReserveHeap(kHeap, 4 * kPage)) {
        return false;
    }
    auto context = access.Context();
    std::array<std::byte, 32> data{};
    for (unsigned i = 0; i < data.size(); ++i) {
        data[i] = std::byte(i + 1);
    }
    constexpr auto unaligned = kData + kPage - 3;
    std::array<std::byte, 32> out{};
    if (!BIWA_MEM_STORE(&context, unaligned, data.data(), data.size()) ||
        !BIWA_MEM_LOAD(&context, unaligned, out.data(), out.size()) || out != data || access.lookups != 2) {
        return false;
    }
    std::uint64_t value = UINT64_C(0x2233445566778899), loaded = 0;
    if (!BIWA_MEM_STORE(&context, kData + 1, &value, sizeof(value)) ||
        !BIWA_MEM_LOAD(&context, kData + 1, &loaded, sizeof(loaded)) || loaded != value || access.lookups != 2) {
        return false;
    }

    // A direct same-value store must invalidate a reservation made through checked memory.
    const auto word = std::span(&value, 1);
    bool stored = true;
    if (!memory.ReadExclusive(kData + 8, std::as_writable_bytes(word)) ||
        !BIWA_MEM_STORE(&context, kData + 8, &value, sizeof(value)) ||
        !memory.WriteExclusive(kData + 8, std::as_bytes(word), stored) || stored) {
        return false;
    }

    if (memory.UpdateCodeDataProtection(kData + kPage, kPage, GuestAccess::kRead, true) != GuestProtectionResult::kOk ||
        BIWA_MEM_STORE(&context, unaligned, data.data(), data.size()) ||
        BIWA_MEM_LOAD(&context, unaligned, out.data(), out.size()) ||
        BIWA_MEM_STORE(&context, kData + kPage, &value, sizeof(value)) ||
        !BIWA_MEM_LOAD(&context, unaligned, out.data(), 2) || out[0] != data[0] || out[1] != data[1]) {
        return false;
    }
    const auto shared = kData + 2 * kPage;
    if (!BIWA_MEM_LOAD(&context, shared, &loaded, sizeof(loaded)) ||
        !memory.Unmap(shared, kPage, GuestMemoryType::kShared) ||
        BIWA_MEM_LOAD(&context, shared, &loaded, sizeof(loaded)) ||
        BIWA_MEM_LOAD(&context, UINT64_MAX - 2, &loaded, sizeof(loaded))) {
        return false;
    }

    if (memory.ResizeHeap(2 * kPage + 39) != kHeap ||
        !BIWA_MEM_STORE(&context, kHeap + kPage + 3, data.data(), data.size()) ||
        !BIWA_MEM_STORE(&context, kHeap + 2 * kPage + 3, data.data(), data.size()) ||
        memory.ResizeHeap(kPage + 3) != kHeap || BIWA_MEM_STORE(&context, kHeap + kPage + 3, &value, sizeof(value)) ||
        memory.ResizeHeap(2 * kPage + 39) != kHeap) {
        return false;
    }
    const std::array<std::byte, 32> zero{};
    return BIWA_MEM_LOAD(&context, kHeap + kPage + 3, out.data(), out.size()) && out == zero &&
           BIWA_MEM_LOAD(&context, kHeap + 2 * kPage + 3, out.data(), out.size()) && out == zero;
}

bool SetPageWritable(void* page, bool writable) {
#ifdef _WIN32
    DWORD previous;
    return VirtualProtect(page, kPage, writable ? PAGE_READWRITE : PAGE_READONLY, &previous) != 0;
#else
    return mprotect(page, kPage, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
#endif
}

bool TestReadOnlyExclusivePair() {
    GuestMemory memory{2 * kPage};
    const std::array<std::uint64_t, 2> values{42, 64};
    if (!memory.ReserveFastmem() || !memory.Map(kPage, kPage, kReadWrite, std::as_bytes(std::span(values)))) {
        return false;
    }
    auto* const page = memory.Fastmem()->base + kPage;
    if (!SetPageWritable(page, false)) {
        return false;
    }
    using biwa::a64::Step;
    using biwa::a64::StepResult;
    BiwaCpu cpu{};
    cpu.x[0] = reinterpret_cast<std::uintptr_t>(page);
    if (Step(cpu, 0xc87f0801) != StepResult::kOk || cpu.x[1] != values[0] || cpu.x[2] != values[1] ||
        !SetPageWritable(page, true)) {  // LDXP X1, X2, [X0] from a host read-only page.
        return false;
    }
    const std::uint64_t other = 95;
    if (!memory.Write(kPage + 8, std::as_bytes(std::span(&other, 1)))) {
        return false;
    }
    // CAS must compare both halves, including one changed since the acquire loads.
    return Step(cpu, 0xc8230801) == StepResult::kOk && cpu.x[3] == 1;  // STXP W3, X1, X2, [X0].
}

}  // namespace

int main() {
    if (!TestFastmem()) {
        std::cerr << "Fastmem mapping, access, or invalidation failed\n";
        return 1;
    }
    if (!TestReadOnlyExclusivePair()) {
        std::cerr << "LDXP/STXP did not preserve read-only load and CAS behavior\n";
        return 1;
    }
    return 0;
}
