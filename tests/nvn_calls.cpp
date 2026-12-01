// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <iostream>
#include <span>
#include <string_view>

#include "biwa/graphics/nvn.h"
#include "biwa/runtime/memory.h"

namespace {

using biwa::graphics::NvnFrame;
using biwa::runtime::GuestAccess;
using biwa::runtime::GuestMemory;

constexpr std::uint64_t kMemory = 0x10000;
constexpr std::uint64_t kSlots = 0x20000;

bool Read(void* state, std::uint64_t address, void* output, std::size_t size) {
    return static_cast<GuestMemory*>(state)->Read(address, {static_cast<std::byte*>(output), size});
}

bool Write(void* state, std::uint64_t address, const void* data, std::size_t size) {
    return static_cast<GuestMemory*>(state)->Write(address, {static_cast<const std::byte*>(data), size});
}

BiwaGuestThunk Slot(BiwaNsoContext& context, std::uint64_t address) {
    if (address < context.thunk_base || (address - context.thunk_base) % 4 != 0) {
        return nullptr;
    }
    const auto index = (address - context.thunk_base) / 4;
    return index < context.thunk_count ? context.thunks[index] : nullptr;
}

BiwaGuestThunk Find(GuestMemory& memory, BiwaNsoContext& context, BiwaGuestThunk lookup, std::string_view name) {
    if (!Write(&memory, kMemory + 1, name.data(), name.size()) ||
        !Write(&memory, kMemory + 1 + name.size(), "", 1)) {
        return nullptr;
    }
    BiwaCpu cpu{};
    cpu.x[1] = kMemory + 1;
    if (lookup(&cpu, &context) != BIWA_NSO_OK) {
        return nullptr;
    }
    return Slot(context, cpu.x[0]);
}

}  // namespace

int main() {
    GuestMemory memory;
    if (!memory.Map(kMemory, 0x300, GuestAccess::kRead | GuestAccess::kWrite)) {
        return 1;
    }
    constexpr biwa::graphics::NvnObjects objects{kMemory + 0x100, kMemory + 0x108, kMemory + 0x110,
                                                 kMemory + 0x118, kMemory + 0x120};
    NvnFrame nvn(biwa::graphics::FrameMode::kOffscreen, objects);
    const auto slots = NvnFrame::Thunks();
    BiwaNsoContext context{
        .state = &memory, .read = Read, .write = Write, .port_data = &nvn, .thunk_base = kSlots,
        .thunks = slots.data(), .thunk_count = slots.size(),
    };

    BiwaCpu cpu{};
    cpu.x[0] = kMemory - 1;
    if (NvnFrame::Bootstrap(&cpu, &context) != BIWA_NSO_MEMORY_FAULT || context.fault_address != kMemory - 1) {
        std::cerr << "Bootstrap should report an unmapped name\n";
        return 1;
    }
    constexpr char bootstrap[] = "nvnDeviceGetProcAddress";
    if (!Write(&memory, kMemory, bootstrap, sizeof(bootstrap))) {
        return 1;
    }
    cpu.x[0] = kMemory;
    if (NvnFrame::Bootstrap(&cpu, &context) != BIWA_NSO_OK || cpu.x[0] != kSlots) {
        std::cerr << "Bootstrap should return a guest procedure slot\n";
        return 1;
    }
    const auto lookup = Slot(context, cpu.x[0]);
    if (!lookup) {
        return 1;
    }
    const auto acquire = Find(memory, context, lookup, "nvnQueueAcquireTexture");
    const auto submit = Find(memory, context, lookup, "nvnQueueSubmitCommands");
    const auto present = Find(memory, context, lookup, "nvnQueuePresentTexture");
    if (!acquire || !submit || !present) {
        std::cerr << "NVN procedures should resolve by name\n";
        return 1;
    }

    cpu.x[0] = objects.queue;
    cpu.x[1] = objects.window;
    cpu.x[2] = kMemory - 4;
    if (acquire(&cpu, &context) != BIWA_NSO_MEMORY_FAULT || context.fault_address != kMemory - 4) {
        std::cerr << "Acquire should validate the guest index destination before changing state\n";
        return 1;
    }
    constexpr std::uint64_t index = kMemory + 0x200;
    std::int32_t value = -1;
    cpu.x[2] = index;
    if (!Write(&memory, index, &value, sizeof(value)) || acquire(&cpu, &context) != BIWA_NSO_OK || cpu.x[0] != 0 ||
        !Read(&memory, index, &value, sizeof(value)) || value != 0) {
        std::cerr << "A valid destination should acquire texture zero after a failed acquire\n";
        return 1;
    }
    cpu.x[0] = objects.queue;
    if (acquire(&cpu, &context) != BIWA_NSO_OK || cpu.x[0] != 1) {
        std::cerr << "A texture already acquired should report a busy result\n";
        return 1;
    }
    cpu.x[0] = objects.queue;
    cpu.x[1] = 1;
    cpu.x[2] = kMemory - 8;
    if (submit(&cpu, &context) != BIWA_NSO_MEMORY_FAULT || context.fault_address != kMemory - 8) {
        std::cerr << "Submission should check guest command handle addresses\n";
        return 1;
    }
    cpu.x[0] = objects.queue;
    cpu.x[1] = objects.window;
    cpu.x[2] = 0;
    if (present(&cpu, &context) != BIWA_NSO_HOST_CALLBACK_FAILED || !nvn.failure() ||
        !nvn.failure()->message().starts_with("nvnQueuePresentTexture") || nvn.frames() != 0) {
        std::cerr << "Failed submission should leave the texture unsubmitted\n";
        return 1;
    }
    return 0;
}
