// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <ostream>
#include <new>
#include <span>
#include <system_error>
#include <tuple>

#include "biwa/a64/a64_sem.h"
#include "horizon_result.h"
#include "ipc.h"
#include "trace.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace biwa::runtime {
namespace {

constexpr std::size_t kMaxThreads = 64;
constexpr std::uint64_t kPageSize = 4096;
constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;
constexpr std::uint32_t kWaiters = 0x40000000;
constexpr auto kOutOfMemory = KernelResult(104);
constexpr auto kOutOfHandles = KernelResult(105);
constexpr auto kInvalidPriority = KernelResult(112);
constexpr auto kInvalidCoreId = KernelResult(113);
constexpr auto kInvalidCombination = KernelResult(116);
constexpr std::int32_t kProcessCore = 0;
constexpr std::int32_t kAnyCore = -1;
constexpr std::int32_t kUseProcessCore = -2;
constexpr std::int32_t kKeepIdealCore = -3;
constexpr auto kTimedOut = KernelResult(117);
constexpr auto kCancelled = KernelResult(118);
constexpr auto kOutOfRange = KernelResult(119);
constexpr auto kInvalidState = KernelResult(125);

std::chrono::steady_clock::time_point Deadline(std::int64_t ns) {
    using Clock = std::chrono::steady_clock;
    if (ns < 0) {
        return Clock::time_point::max();
    }
    const auto now = Clock::now();
    const auto delay = std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns));
    return now + std::min(delay, Clock::time_point::max() - now);
}

BiwaNsoResult Complete(BiwaCpu& cpu, std::uint32_t result) {
    cpu.x[0] = result;
    return BIWA_NSO_OK;
}

}  // namespace

GuestThreads::GuestThreads(GuestMemory& memory, BiwaCpu& main, const BootOptions& options, BiwaNsoControl& control,
                           const Ipc& ipc)
    : memory_(memory), options_(options), control_(control), ipc_(ipc), next_id_(options.identity.thread_id),
      main_tlr_(main.tpidrro_el0) {
    auto& thread = threads_.emplace_back();
    thread.cpu = &main;
    thread.id = options.identity.thread_id;
    thread.handle = options.identity.thread_handle;
    thread.handle_open = thread.handle != 0;
    thread.priority = 44;
    thread.state = State::kRunnable;
}

GuestThreads::~GuestThreads() {
    Stop();
    JoinWorkers();
}

void GuestThreads::Stop() {
    const std::lock_guard lock(mutex_);
    biwa_nso_stop(&control_);
    for (auto& thread : threads_) {
        thread.ready.notify_one();
    }
    exited_.notify_all();
}

void GuestThreads::Join(Thread& thread) {
#ifdef _WIN32
    if (thread.native) {
        WaitForSingleObject(thread.native, INFINITE);
        CloseHandle(thread.native);
        thread.native = nullptr;
    }
#else
    if (thread.native.joinable()) {
        thread.native.join();
    }
#endif
}

void GuestThreads::JoinWorkers() {
    for (auto& thread : threads_) {
        Join(thread);
    }
}

void GuestThreads::WaitAfterMainExit() {
    std::unique_lock lock(mutex_);
    threads_.front().state = State::kExited;
    WakeReady();
    exited_.wait(lock, [&] {
        return biwa_nso_stopped(&control_) || std::ranges::all_of(threads_, [](const Thread& thread) {
            return thread.state == State::kExited || thread.state == State::kCreated;
        });
    });
}

GuestThreads::Thread* GuestThreads::Find(std::uint32_t handle) {
    const auto found = std::ranges::find_if(threads_, [handle](const Thread& thread) {
        return thread.handle_open && thread.handle == handle;
    });
    return found == threads_.end() ? nullptr : &*found;
}

GuestThreads::Thread* GuestThreads::Current(const BiwaCpu& cpu) {
    if (options_.cooperative_threads) {
        return &threads_[current_];
    }
    const auto found = std::ranges::find_if(threads_, [&cpu](const Thread& thread) { return thread.cpu == &cpu; });
    return found == threads_.end() ? nullptr : &*found;
}

std::optional<std::uint64_t> GuestThreads::Id(const BiwaCpu& cpu, std::uint32_t handle) {
    const std::lock_guard lock(mutex_);
    const auto* thread = handle == kCurrentThreadHandle ? Current(cpu) : Find(handle);
    return thread ? std::optional{thread->id} : std::nullopt;
}

bool GuestThreads::Close(std::uint32_t handle) {
    const std::lock_guard lock(mutex_);
    auto* thread = Find(handle);
    if (!thread) {
        return false;
    }
    thread->handle_open = false;
    if (thread->state == State::kCreated) {
        thread->state = State::kExited;
        WakeReady();
        exited_.notify_all();
    }
    return true;
}

BiwaNsoResult GuestThreads::Create(BiwaCpu& cpu) {
    const auto entry = cpu.x[1];
    const auto argument = cpu.x[2];
    const auto sp = cpu.x[3];
    const auto priority = static_cast<std::uint32_t>(cpu.x[4]);
    const auto requested_core = static_cast<std::int32_t>(cpu.x[5]);
    const auto core = requested_core == kUseProcessCore ? kProcessCore : requested_core;
    cpu.x[1] = 0;
    if (entry % 4 != 0 || sp % 16 != 0 || sp < 16 ||
        !memory_.CanAccess(entry, 4, GuestAccess::kExecute) || !memory_.CanAccess(sp - 16, 16, GuestAccess::kWrite)) {
        return Complete(cpu, kResultInvalidPointer);
    }
    if (priority > 63) {
        return Complete(cpu, kInvalidPriority);
    }
    if (core < kAnyCore || core > 2) {
        return Complete(cpu, kInvalidCoreId);
    }
    if (next_handle_ == threads_.front().handle) {
        ++next_handle_;
    }
    if (next_handle_ >= 0x10000) {
        return Complete(cpu, kOutOfHandles);
    }
    // Resolve joins before recycling a closed, exited thread's slot.
    WakeReady();
    const auto free = std::ranges::find_if(threads_.begin() + 1, threads_.end(), [](const Thread& thread) {
        return thread.state == State::kExited && !thread.handle_open;
    });
    const auto slot = static_cast<std::size_t>(free - threads_.begin());
    if (slot == kMaxThreads) {
        return Complete(cpu, kOutOfHandles);
    }
    const auto tlr = main_tlr_ + slot * kPageSize;
    const auto page = tlr & ~(kPageSize - 1);
    std::array<std::byte, kPageSize> initial{};
    std::memcpy(initial.data() + (tlr - page) + kGuestTlrHandleOffset, &next_handle_, sizeof(next_handle_));
    if (free == threads_.end()) {
        try {
            threads_.emplace_back();
            if (!memory_.Map(page, initial.size(), kReadWrite, initial, GuestMemoryType::kThreadLocal)) {
                threads_.pop_back();
                return Complete(cpu, kOutOfMemory);
            }
        } catch (const std::bad_alloc&) {
            if (threads_.size() > slot) {
                threads_.pop_back();
            }
            return Complete(cpu, kOutOfMemory);
        }
    } else {
        Join(*free);
        if (!memory_.Write(page, initial)) {
            return Complete(cpu, kResultInvalidPointer);
        }
    }
    auto& thread = threads_[slot];
    thread.storage = {};
    thread.cpu = &thread.storage;
    thread.id = ++next_id_;
    thread.handle = next_handle_++;
    thread.handle_open = true;
    thread.priority = priority;
    thread.ideal_core = core;
    thread.affinity_mask = core == kAnyCore ? kGuestApplicationCoreMask : UINT64_C(1) << core;
    thread.state = State::kCreated;
    thread.deadline = Clock::time_point::max();
    thread.join_count = 0;
    thread.cancel_pending = false;
    thread.owner = this;
    thread.cpu->pc = entry;
    thread.cpu->sp = sp;
    thread.cpu->x[0] = argument;
    thread.cpu->x[30] = cpu.thread->return_pc;
    thread.cpu->tpidrro_el0 = tlr;
    cpu.x[1] = thread.handle;
    return Complete(cpu, 0);
}

BiwaNsoResult GuestThreads::SetCoreMask(Thread& thread) {
    auto& cpu = *thread.cpu;
    const auto handle = static_cast<std::uint32_t>(cpu.x[0]);
    auto* target = handle == kCurrentThreadHandle ? &thread : Find(handle);
    if (!target) {
        return Complete(cpu, kResultInvalidHandle);
    }
    auto core = static_cast<std::int32_t>(cpu.x[1]);
    auto mask = cpu.x[2];
    if (core == kUseProcessCore) {
        core = kProcessCore;
        mask = UINT64_C(1) << core;
    } else if (core == kKeepIdealCore) {
        core = target->ideal_core;
    }
    if (core < kAnyCore || core > 2 || (mask & ~kGuestApplicationCoreMask) != 0) {
        return Complete(cpu, kInvalidCoreId);
    }
    if (mask == 0 || (core >= 0 && (mask & (UINT64_C(1) << core)) == 0)) {
        return Complete(cpu, kInvalidCombination);
    }
    // Horizon stores the virtual affinity independently of the host scheduler.
    target->ideal_core = core;
    target->affinity_mask = mask;
    return Complete(cpu, 0);
}

BiwaNsoResult GuestThreads::Start(BiwaCpu& cpu) {
    auto* thread = Find(static_cast<std::uint32_t>(cpu.x[0]));
    if (!thread) {
        return Complete(cpu, kResultInvalidHandle);
    }
    if (thread->state != State::kCreated) {
        return Complete(cpu, kInvalidState);
    }
    if (!options_.cooperative_threads) {
#ifdef _WIN32
        constexpr SIZE_T kStackReservation = 2 * 1024 * 1024;
        thread->native = CreateThread(nullptr, kStackReservation, [](void* argument) -> DWORD {
            auto& worker = *static_cast<Thread*>(argument);
            worker.owner->Run(worker);
            return 0;
        }, thread, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!thread->native) {
            return Complete(cpu, kOutOfMemory);
        }
#else
        try {
            thread->native = std::thread([this, thread] { Run(*thread); });
        } catch (const std::system_error&) {
            return Complete(cpu, kOutOfMemory);
        }
#endif
    }
    thread->state = State::kRunnable;
    return Complete(cpu, 0);
}

void GuestThreads::Run(Thread& thread) {
    runner_(*thread.cpu);
    memory_.ClearExclusive(thread.cpu);
    const std::lock_guard lock(mutex_);
    thread.state = State::kExited;
    thread.deadline = Clock::time_point::max();
    thread.join_count = 0;
    WakeReady();
    exited_.notify_all();
}

GuestThreads::Clock::time_point GuestThreads::ReadyAt(const WaitTarget& target) const {
    if (target.event) {
        return ipc_.EventDeadline(*target.event);
    }
    return threads_[target.thread].state == State::kExited ? Clock::time_point::min() : Clock::time_point::max();
}

std::string GuestThreads::DescribeWaits(const GuestTrace& trace) {
    const std::lock_guard lock(mutex_);
    if (biwa_nso_stopped(&control_)) return {};
    std::string text;
    for (const auto& t : threads_) {
        if (t.state == State::kCreated || t.state == State::kExited) continue;
        text += std::format("  thread {:#x}", t.handle);
        if (t.state == State::kRunnable) {
            // A running CPU can change registers without taking the thread lock.
            text += " runnable\n";
            continue;
        }
        if (t.state == State::kSleeping) text += " sleep";
        if (t.state == State::kJoin) {
            text += " wait";
            for (const auto& target : std::span(t.joins).first(t.join_count)) {
                text += std::format(" {}={:#x}", target.event ? target.event->Name() : "thread", target.handle);
            }
        }
        if (t.state == State::kCondition) text += std::format(" condition={:#x}", t.condition);
        if (t.state == State::kMutex || t.state == State::kCondition) {
            text += std::format(" mutex={:#x}", t.mutex);
            if (const auto tag = memory_.ReadSyncWord(t.mutex)) text += std::format(" owner={:#x}", *tag & ~kWaiters);
        }
        if (t.deadline != Clock::time_point::max()) {
            text += std::format(" remaining_ms={}", std::chrono::duration_cast<std::chrono::milliseconds>(
                t.deadline - Clock::now()).count());
        }
        text += trace.WaitSites(*t.cpu) + "\n";
    }
    return text;
}

void GuestThreads::WatchProgress(std::stop_token stop, GuestTrace& trace) {
    std::mutex timer;
    std::condition_variable_any tick;
    std::unique_lock lock(timer);
    auto last = options_.frame_counter->load(std::memory_order_relaxed);
    auto since = Clock::now();
    auto next = since + options_.progress_timeout;
    while (!stop.stop_requested()) {
        tick.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
        if (stop.stop_requested() || biwa_nso_stopped(&control_)) break;
        const auto now = Clock::now();
        const auto frame = options_.frame_counter->load(std::memory_order_relaxed);
        if (frame != last) {
            last = frame;
            since = now;
            next = now + options_.progress_timeout;
        } else if (now >= next) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - since);
            const auto report = std::format("Progress timeout frame={} seconds={}\n{}", frame, elapsed.count(),
                                            DescribeWaits(trace));
            // Never perform stream I/O under the scheduler lock.
            const std::lock_guard output(trace.DebugMutex());
            *options_.diagnostic_output << report << std::flush;
            next = now + options_.progress_timeout;
        }
    }
}

void GuestThreads::RefreshEventWaits() {
    const std::lock_guard lock(mutex_);
    WakeReady();
    for (auto& thread : threads_) {
        if (thread.state == State::kJoin) {
            thread.ready.notify_one();
        }
    }
}

BiwaNsoResult GuestThreads::Wait(Thread& thread) {
    auto& cpu = *thread.cpu;
    const auto count = static_cast<std::uint32_t>(cpu.x[2]);
    const auto delay = std::bit_cast<std::int64_t>(cpu.x[3]);
    std::array<std::uint32_t, kMaxWaitHandles> handles;
    if (count > handles.size()) {
        return Complete(cpu, kOutOfRange);
    }
    if (count != 0 && !memory_.Read(cpu.x[1], std::as_writable_bytes(std::span(handles).first(count)))) {
        return Complete(cpu, kResultInvalidPointer);
    }
    // Look up wait objects under the thread lock. IPC handlers never acquire the thread lock.
    for (std::size_t i = 0; i < count; ++i) {
        auto& wait = thread.joins[i];
        wait.handle = handles[i];
        wait.event = ipc_.WaitEvent(handles[i]);
        if (wait.event) {
            continue;
        }
        const auto* target = Find(handles[i]);
        if (!target) {
            return Complete(cpu, kResultInvalidHandle);
        }
        const auto it = std::ranges::find_if(threads_, [target](const Thread& other) { return &other == target; });
        wait.thread = static_cast<std::uint8_t>(it - threads_.begin());
    }
    const auto now = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        if (ReadyAt(thread.joins[i]) <= now) {
            cpu.x[1] = i;
            return Complete(cpu, 0);
        }
    }
    cpu.x[1] = 0;
    if (delay == 0) {
        return Complete(cpu, kTimedOut);
    }
    if (std::exchange(thread.cancel_pending, false)) {
        return Complete(cpu, kCancelled);
    }
    thread.join_count = count;
    thread.state = State::kJoin;
    thread.deadline = Deadline(delay);
    return BIWA_NSO_YIELD;
}

BiwaNsoResult GuestThreads::Lock(Thread& thread) {
    auto& cpu = *thread.cpu;
    const auto owner = static_cast<std::uint32_t>(cpu.x[0]);
    const auto address = cpu.x[1];
    const auto word = memory_.ReadSyncWord(address);
    if (!word) {
        return Complete(cpu, kResultInvalidPointer);
    }
    // An owner can release in guest code before the contender reaches the SVC.
    if (*word != (owner | kWaiters)) {
        return Complete(cpu, 0);
    }
    if (thread.handle == 0 || static_cast<std::uint32_t>(cpu.x[2]) != thread.handle ||
        owner == thread.handle || !Find(owner)) {
        return Complete(cpu, kResultInvalidHandle);
    }
    thread.state = State::kMutex;
    thread.mutex = address;
    thread.order = next_order_++;
    return BIWA_NSO_YIELD;
}

void GuestThreads::Wake(Thread& thread, std::uint32_t result) {
    thread.state = State::kRunnable;
    thread.deadline = Clock::time_point::max();
    thread.join_count = 0;
    thread.join_ready = Clock::time_point::max();
    thread.cpu->x[0] = result;
    thread.ready.notify_one();
}

GuestThreads::Thread* GuestThreads::FirstWaiter(State state, std::uint64_t address) {
    Thread* first = nullptr;
    for (auto& thread : threads_) {
        const auto key = state == State::kMutex ? thread.mutex : thread.condition;
        if (thread.state == state && key == address &&
            (!first || std::tie(thread.priority, thread.order) < std::tie(first->priority, first->order))) {
            first = &thread;
        }
    }
    return first;
}

bool GuestThreads::ReleaseMutex(std::uint64_t address) {
    auto* next = FirstWaiter(State::kMutex, address);
    const bool more = next && std::ranges::any_of(threads_, [&](const Thread& thread) {
        return &thread != next && thread.state == State::kMutex && thread.mutex == address;
    });
    const auto tag = next ? next->handle | (more ? kWaiters : 0) : 0;
    if (!memory_.WriteSyncWord(address, tag)) {
        return false;
    }
    if (next) {
        Wake(*next, 0);
    }
    return true;
}

bool GuestThreads::HasConditionWaiter(std::uint64_t address) const {
    return std::ranges::any_of(threads_, [address](const Thread& thread) {
        return thread.state == State::kCondition && thread.condition == address;
    });
}

BiwaNsoResult GuestThreads::WaitCondition(Thread& thread) {
    auto& cpu = *thread.cpu;
    const auto mutex = cpu.x[0];
    const auto condition = cpu.x[1];
    const auto delay = std::bit_cast<std::int64_t>(cpu.x[3]);
    const auto tag = memory_.ReadSyncWord(mutex);
    if (!tag || mutex == condition || !memory_.ReadSyncWord(condition)) {
        return Complete(cpu, kResultInvalidPointer);
    }
    if (thread.handle == 0 || static_cast<std::uint32_t>(cpu.x[2]) != thread.handle ||
        (*tag & ~kWaiters) != thread.handle) {
        return Complete(cpu, kResultInvalidHandle);
    }
    // Publish the waiter hint before handing the mutex to another thread.
    if (!memory_.WriteSyncWord(condition, delay != 0 || HasConditionWaiter(condition))) {
        return Complete(cpu, kResultInvalidPointer);
    }
    if (!ReleaseMutex(mutex)) {
        if (!HasConditionWaiter(condition)) {
            (void)memory_.WriteSyncWord(condition, 0);
        }
        return Complete(cpu, kResultInvalidPointer);
    }
    if (delay == 0) {
        return Complete(cpu, kTimedOut);
    }
    thread.state = State::kCondition;
    thread.mutex = mutex;
    thread.condition = condition;
    thread.deadline = Deadline(delay);
    thread.order = next_order_++;
    return BIWA_NSO_YIELD;
}

void GuestThreads::Reacquire(Thread& thread) {
    const auto word = memory_.ReadSyncWord(thread.mutex);
    if (!word) {
        Wake(thread, kResultInvalidPointer);
        return;
    }
    auto expected = *word;
    for (;;) {
        const bool available = expected == 0;
        const auto tag = available ? thread.handle : expected | kWaiters;
        const auto exchanged = memory_.CompareExchangeSyncWord(thread.mutex, expected, tag);
        if (!exchanged) {
            Wake(thread, kResultInvalidPointer);
            return;
        }
        if (!*exchanged) {
            continue;
        }
        if (available) {
            Wake(thread, 0);
        } else {
            thread.state = State::kMutex;
            thread.deadline = Clock::time_point::max();
            thread.order = next_order_++;
        }
        return;
    }
}

void GuestThreads::SignalCondition(std::uint64_t address, std::int32_t count) {
    if (!memory_.ReadSyncWord(address)) {
        return;
    }
    WakeReady();
    const auto limit = count > 0 ? static_cast<std::size_t>(count) : kMaxThreads;
    for (std::size_t i = 0; i < limit; ++i) {
        auto* next = FirstWaiter(State::kCondition, address);
        if (!next) {
            break;
        }
        Reacquire(*next);
    }
    if (!HasConditionWaiter(address)) {
        (void)memory_.WriteSyncWord(address, 0);
    }
}

GuestThreads::Clock::time_point GuestThreads::WakeReady() {
    const auto now = Clock::now();
    auto nearest = Clock::time_point::max();
    for (auto& thread : threads_) {
        if (thread.state == State::kJoin) {
            thread.join_ready = Clock::time_point::max();
            for (std::size_t i = 0; i < thread.join_count; ++i) {
                const auto ready = ReadyAt(thread.joins[i]);
                if (ready <= now) {
                    thread.cpu->x[1] = i;
                    Wake(thread, 0);
                    break;
                }
                thread.join_ready = std::min(thread.join_ready, ready);
            }
        }
        if (thread.deadline <= now) {
            if (thread.state == State::kSleeping) {
                Wake(thread, 0);
            } else if (thread.state == State::kCondition) {
                const auto condition = thread.condition;
                Wake(thread, kTimedOut);
                if (!HasConditionWaiter(condition)) {
                    (void)memory_.WriteSyncWord(condition, 0);
                }
            } else {
                Wake(thread, kTimedOut);
            }
        }
        nearest = std::min({nearest, thread.deadline, thread.join_ready});
    }
    return nearest;
}

BiwaCpu* GuestThreads::Schedule(BiwaCpu& cpu, bool returned) {
    if (returned) {
        threads_[current_].state = State::kExited;
    }
    while (true) {
        const auto nearest = WakeReady();
        for (std::size_t i = 1; i <= threads_.size(); ++i) {
            const auto slot = (current_ + i) % threads_.size();
            if (threads_[slot].state != State::kRunnable) {
                continue;
            }
            if (slot != current_) {
                sem_clrex(&cpu);
                memory_.ClearExclusive();
            }
            current_ = slot;
            return threads_[slot].cpu;
        }
        if (nearest == Clock::time_point::max()) {
            return nullptr;
        }
        std::this_thread::sleep_until(nearest);
    }
}

BiwaNsoResult GuestThreads::CallLocked(Thread& thread, std::uint16_t svc, std::unique_lock<std::mutex>& lock) {
    auto& cpu = *thread.cpu;
    switch (svc) {
        case 0x08:  // CreateThread
            return Create(cpu);
        case 0x09:  // StartThread
            return Start(cpu);
        case 0x0a:  // ExitThread
            if (!options_.cooperative_threads) {
                return BIWA_NSO_THREAD_EXIT;
            }
            thread.state = State::kExited;
            return BIWA_NSO_YIELD;
        case 0x0b: {  // SleepThread
            const auto delay = std::bit_cast<std::int64_t>(cpu.x[0]);
            if (delay > 0) {
                thread.state = State::kSleeping;
                thread.deadline = Deadline(delay);
            } else if (!options_.cooperative_threads) {
                lock.unlock();
                std::this_thread::yield();
                return BIWA_NSO_OK;
            }
            return BIWA_NSO_YIELD;
        }
        case 0x0c: {  // GetThreadPriority
            const auto handle = static_cast<std::uint32_t>(cpu.x[1]);
            const auto* target = handle == kCurrentThreadHandle ? &thread : Find(handle);
            cpu.x[1] = target ? target->priority : 0;
            return Complete(cpu, target ? 0 : kResultInvalidHandle);
        }
        case 0x0e: {  // GetThreadCoreMask
            // The AArch64 SVC wrapper supplies the handle in W2 and copies
            // W1 and X2 into the caller's output pointers after the trap.
            const auto handle = static_cast<std::uint32_t>(cpu.x[2]);
            const auto* target = handle == kCurrentThreadHandle ? &thread : Find(handle);
            cpu.x[1] = target ? static_cast<std::uint32_t>(target->ideal_core) : 0;
            cpu.x[2] = target ? target->affinity_mask : 0;
            return Complete(cpu, target ? 0 : kResultInvalidHandle);
        }
        case 0x0f:  // SetThreadCoreMask
            return SetCoreMask(thread);
        case 0x10:  // GetCurrentProcessorNumber
            return Complete(cpu, static_cast<std::uint32_t>(thread.ideal_core >= 0 ? thread.ideal_core
                                                        : std::countr_zero(thread.affinity_mask)));
        case 0x18:  // WaitSynchronization
            return Wait(thread);
        case 0x19: {  // CancelSynchronization
            const auto handle = static_cast<std::uint32_t>(cpu.x[0]);
            auto* target = handle == kCurrentThreadHandle ? &thread : Find(handle);
            if (!target) {
                return Complete(cpu, kResultInvalidHandle);
            }
            WakeReady();
            if (target->state == State::kJoin) {
                Wake(*target, kCancelled);
            } else {
                target->cancel_pending = true;
            }
            return Complete(cpu, 0);
        }
        case 0x1a:  // ArbitrateLock
            return Lock(thread);
        case 0x1b: {  // ArbitrateUnlock
            const auto address = cpu.x[0];
            const auto tag = memory_.ReadSyncWord(address);
            if (!tag) {
                return Complete(cpu, kResultInvalidPointer);
            }
            if (thread.handle == 0 || (*tag & ~kWaiters) != thread.handle) {
                return Complete(cpu, kResultInvalidHandle);
            }
            return Complete(cpu, ReleaseMutex(address) ? 0 : kResultInvalidPointer);
        }
        case 0x1c:  // WaitProcessWideKeyAtomic
            return WaitCondition(thread);
        case 0x1d:  // SignalProcessWideKey
            SignalCondition(cpu.x[0], static_cast<std::int32_t>(cpu.x[1]));
            return BIWA_NSO_OK;
        default:
            return BIWA_NSO_SUPERVISOR_CALL;
    }
}

BiwaNsoResult GuestThreads::Call(BiwaCpu& cpu, std::uint16_t svc) {
    std::unique_lock lock(mutex_);
    if (biwa_nso_stopped(&control_)) {
        return BIWA_NSO_BLOCK_LIMIT;
    }
    auto* thread = Current(cpu);
    if (!thread) {
        return Complete(cpu, kResultInvalidHandle);
    }
    const auto result = CallLocked(*thread, svc, lock);
    if (result != BIWA_NSO_YIELD || options_.cooperative_threads) {
        return result;
    }
    while (!biwa_nso_stopped(&control_)) {
        WakeReady();
        if (thread->state == State::kRunnable) {
            return BIWA_NSO_OK;
        }
        const auto next = std::min(thread->deadline, thread->join_ready);
        if (next == Clock::time_point::max()) {
            thread->ready.wait(lock);
        } else {
            thread->ready.wait_until(lock, next);
        }
    }
    return BIWA_NSO_BLOCK_LIMIT;
}

}  // namespace biwa::runtime
