// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <optional>

#include "biwa/runtime/boot.h"

namespace biwa::runtime {

class Ipc;

class GuestThreads {
   public:
    GuestThreads(GuestMemory& memory, BiwaCpu& main, const BootIdentity& identity);

    [[nodiscard]] std::optional<std::uint64_t> Id(std::uint32_t handle);
    [[nodiscard]] bool Close(std::uint32_t handle);
    BiwaCpu* Schedule(BiwaCpu& cpu, bool returned);
    BiwaNsoResult Call(BiwaCpu& cpu, std::uint16_t svc, const Ipc& ipc);

   private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kMaxWaitHandles = 64;
    enum class State { kCreated, kRunnable, kSleeping, kJoin, kMutex, kCondition, kExited };

    struct Thread {
        BiwaCpu storage{};
        BiwaCpu* cpu = nullptr;
        std::uint64_t id = 0;
        std::uint32_t handle = 0;
        bool handle_open = false;
        unsigned priority = 0;
        State state = State::kCreated;
        Clock::time_point deadline = Clock::time_point::max();
        std::array<std::uint8_t, kMaxWaitHandles> joins{};
        std::size_t join_count = 0;
        std::uint64_t mutex = 0;
        std::uint64_t condition = 0;
        std::uint64_t order = 0;
    };

    Thread* Find(std::uint32_t handle);
    BiwaNsoResult Create(BiwaCpu& cpu);
    BiwaNsoResult Wait(BiwaCpu& cpu, const Ipc& ipc);
    BiwaNsoResult Lock(BiwaCpu& cpu);
    BiwaNsoResult WaitCondition(BiwaCpu& cpu);
    void SignalCondition(std::uint64_t address, std::int32_t count);
    bool ReleaseMutex(std::uint64_t address);
    void Wake(Thread& thread, std::uint32_t result);
    std::optional<std::uint32_t> ReadWord(std::uint64_t address) const;
    bool WriteWord(std::uint64_t address, std::uint32_t value);
    Clock::time_point WakeReady();

    GuestMemory& memory_;
    std::deque<Thread> threads_;
    std::size_t current_ = 0;
    std::uint64_t next_id_;
    std::uint32_t next_handle_ = 0x100;
    std::uint64_t next_order_ = 0;
    std::uint64_t main_tlr_;
};

}  // namespace biwa::runtime
