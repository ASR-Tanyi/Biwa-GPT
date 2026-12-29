// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "biwa/runtime/boot.h"
#include "ipc.h"

namespace biwa::runtime {

class GuestTrace;

class GuestThreads {
   public:
    GuestThreads(GuestMemory& memory, BiwaCpu& main, const BootOptions& options, BiwaNsoControl& control, const Ipc& ipc);
    ~GuestThreads();

    void SetRunner(std::function<void(BiwaCpu&)> runner) { runner_ = std::move(runner); }
    void Stop();
    void JoinWorkers();
    void WaitAfterMainExit();
    [[nodiscard]] std::optional<std::uint64_t> Id(const BiwaCpu& cpu, std::uint32_t handle);
    [[nodiscard]] bool Close(std::uint32_t handle);
    BiwaCpu* Schedule(BiwaCpu& cpu, bool returned);
    BiwaNsoResult Call(BiwaCpu& cpu, std::uint16_t svc);
    void RefreshEventWaits();
    void WatchProgress(std::stop_token stop, GuestTrace& trace);

   private:
    std::string DescribeWaits(const GuestTrace& trace);
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kMaxWaitHandles = 64;
    enum class State { kCreated, kRunnable, kSleeping, kJoin, kMutex, kCondition, kExited };

    struct WaitTarget {
        std::optional<IpcEvent> event;
        std::uint32_t handle = 0;
        std::uint8_t thread = 0;
    };

    struct Thread {
        BiwaCpu storage{};
        BiwaCpu* cpu = nullptr;
        std::uint64_t id = 0;
        std::uint32_t handle = 0;
        bool handle_open = false;
        unsigned priority = 0;
        std::int32_t ideal_core = 0;
        std::uint64_t affinity_mask = 1;
        State state = State::kCreated;
        Clock::time_point deadline = Clock::time_point::max();
        std::array<WaitTarget, kMaxWaitHandles> joins{};
        Clock::time_point join_ready = Clock::time_point::max();
        std::size_t join_count = 0;
        bool cancel_pending = false;
        std::uint64_t mutex = 0;
        std::uint64_t condition = 0;
        std::uint64_t order = 0;
        std::condition_variable ready;
        GuestThreads* owner = nullptr;
#ifdef _WIN32
        void* native = nullptr;
#else
        std::thread native;
#endif
    };

    Thread* Find(std::uint32_t handle);
    Thread* Current(const BiwaCpu& cpu);
    BiwaNsoResult Create(BiwaCpu& cpu);
    BiwaNsoResult Start(BiwaCpu& cpu);
    BiwaNsoResult SetCoreMask(Thread& thread);
    static void Join(Thread& thread);
    void Run(Thread& thread);
    BiwaNsoResult Wait(Thread& thread);
    Clock::time_point ReadyAt(const WaitTarget& target) const;
    BiwaNsoResult Lock(Thread& thread);
    BiwaNsoResult WaitCondition(Thread& thread);
    BiwaNsoResult CallLocked(Thread& thread, std::uint16_t svc, std::unique_lock<std::mutex>& lock);
    void SignalCondition(std::uint64_t address, std::int32_t count);
    bool ReleaseMutex(std::uint64_t address);
    void Reacquire(Thread& thread);
    bool HasConditionWaiter(std::uint64_t address) const;
    Thread* FirstWaiter(State state, std::uint64_t address);
    void Wake(Thread& thread, std::uint32_t result);
    Clock::time_point WakeReady();

    GuestMemory& memory_;
    const BootOptions& options_;
    BiwaNsoControl& control_;
    const Ipc& ipc_;
    std::mutex mutex_;
    std::condition_variable exited_;
    std::deque<Thread> threads_;
    std::function<void(BiwaCpu&)> runner_;
    std::size_t current_ = 0;
    std::uint64_t next_id_;
    std::uint32_t next_handle_ = 0x100;
    std::uint64_t next_order_ = 0;
    std::uint64_t main_tlr_;
};

}  // namespace biwa::runtime
