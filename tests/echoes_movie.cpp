// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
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

// A producer can fill the last slot while the consumer processes a buffer.
// The buffer lives on a separate work list. The message only means "check
// the list again". Run the installed call sites against a bounded fake queue.
bool CheckRefill(std::span<const BiwaCodePatch> patches, std::uint64_t site, unsigned reminder) {
    constexpr std::uint64_t base = 0x5000006000;
    constexpr auto capacity = 128u;
    const auto call = std::ranges::find(patches, site, &BiwaCodePatch::offset);
    if (call == patches.end()) return false;
    const auto run = [&](std::uint32_t instruction, unsigned queued) {
        std::deque<unsigned> queue(queued, reminder);
        BiwaCpu cpu{};
        cpu.pc = base + site;
        cpu.x[0] = 0x1000;
        cpu.x[1] = reminder;
        if (biwa::a64::Step(cpu, instruction) != biwa::a64::StepResult::kOk ||
            cpu.x[30] != base + site + 4 || cpu.x[0] != 0x1000 || cpu.x[1] != reminder) return false;
        const bool blocking = cpu.pc == base + 0x2834770;  // nn::os::SendMessageQueue
        if (!blocking && cpu.pc != base + 0x2835c80) return false;  // nn::os::TrySendMessageQueue
        if (queue.size() < capacity) queue.push_back(reminder);
        else if (blocking) return false;  // Only this consumer can free a slot.
        // The stop sender may already be blocked behind the reminders. The
        // consumer must be able to drain pending work and receive that stop.
        const auto stop = reminder + 1;
        bool pending = true;
        for (unsigned i = 0; i <= capacity; ++i) {
            if (pending && queue.size() < capacity) {
                queue.push_back(stop);
                pending = false;
            }
            if (queue.empty()) return false;
            auto message = queue.front();
            queue.pop_front();
            if (message == stop) return i == std::min(queued + 1, capacity);
        }
        return false;
    };
    if (!run(call->expected, 0) || run(call->expected, capacity)) return false;
    for (auto queued : {0u, capacity - 1, capacity}) {
        if (!run(call->replacement, queued)) return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const auto game = biwa::lift::ReadPortRevision(argv[1], "eow-9f221e1a", "main");
    if (!CheckRefill(game.patches, 0x188fa04, 3) || !CheckRefill(game.patches, 0x188fa74, 1) ||
        !CheckRefill(game.patches, 0x188ff50, 3) || !CheckRefill(game.patches, 0x188ff88, 1)) {
        std::cerr << "Movie consumer blocked requeuing work\n";
        return 1;
    }
    for (const auto& patch : game.patches) {
        if (patch.offset == 0x1890d90 || patch.offset == 0x1890dc0) return 1;  // Never drop a stop message.
    }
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
