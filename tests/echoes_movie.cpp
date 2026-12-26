// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <span>

#include "biwa/a64/interpreter.h"
#include "biwa/lift/profile.h"

namespace {

// Run only the port's call site and its guard. Model the guest callback's
// two continuations without needing any code or data from a retail NSO.
bool Release(std::span<const BiwaCodePatch> patches, std::uint32_t& owned, unsigned& releases,
             bool success = true) {
    constexpr std::uint64_t base = 0x5004ac8000;
    BiwaCpu cpu{};
    cpu.pc = base + 0x477a8;
    cpu.x[20] = reinterpret_cast<std::uintptr_t>(&owned);
    cpu.x[0] = cpu.x[20] + 0x10;
    const auto argument = cpu.x[0];
    const auto previous = owned;
    for (int step = 0; step < 4; ++step) {
        const auto it = std::ranges::find(patches, cpu.pc - base, &BiwaCodePatch::offset);
        if (it == patches.end() || biwa::a64::Step(cpu, it->replacement) != biwa::a64::StepResult::kOk)
            return false;
        if (owned != previous || cpu.x[20] != argument - 0x10) return false;
        if (cpu.pc == base + 0x477c0) return !owned;  // Still run port cleanup.
        if (cpu.pc == base + 0x52090) {
            if (!owned || cpu.x[30] != base + 0x477ac || cpu.x[0] != argument) return false;
            ++releases;
            if (success) owned = 0;  // The guest caller clears ownership on success.
            return true;
        }
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const auto port = biwa::lift::ReadPortRevision(argv[1], "eow-9f221e1a", "subsdk1");
    std::uint32_t owned = 0;
    unsigned releases = 0;
    if (!Release(port.patches, owned, releases) || releases != 0) return 1;
    // A failed release leaves the object owned, so the worker must try again.
    owned = 1;
    if (!Release(port.patches, owned, releases, false) || !owned || releases != 1) return 1;
    for (unsigned session = 1; session <= 2; ++session) {
        if (session == 2) owned = 1;
        for (unsigned retry = 0; retry < 3; ++retry) {
            if (!Release(port.patches, owned, releases) || owned || releases != session + 1) {
                std::cerr << "Decoder release count or continuation mismatch on retry " << retry << '\n';
                return 1;
            }
        }
    }
    return 0;
}
