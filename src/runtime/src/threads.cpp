// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"

#include <algorithm>
#include <array>
#include <bit>
#include <new>
#include <span>
#include <thread>
#include <tuple>

#include "biwa/a64/a64_sem.h"
#include "horizon_result.h"
#include "ipc.h"

namespace biwa::runtime {
namespace {

constexpr std::size_t kMaxThreads = 64;
constexpr std::uint8_t kIdleEvent = UINT8_MAX;
constexpr std::uint64_t kPageSize = 4096;
constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;
constexpr std::uint32_t kWaiters = 0x40000000;
constexpr auto kOutOfMemory = KernelResult(104);
constexpr auto kOutOfHandles = KernelResult(105);
constexpr auto kInvalidPriority = KernelResult(112);
constexpr auto kInvalidCoreId = KernelResult(113);
constexpr auto kTimedOut = KernelResult(117);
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

GuestThreads::GuestThreads(GuestMemory& memory, BiwaCpu& main, const BootIdentity& identity)
    : memory_(memory), next_id_(identity.thread_id), main_tlr_(main.tpidrro_el0) {
    threads_.push_back({.cpu = &main, .id = identity.thread_id, .handle = identity.thread_handle,
                        .handle_open = identity.thread_handle != 0, .priority = 44, .state = State::kRunnable});
}

GuestThreads::Thread* GuestThreads::Find(std::uint32_t handle) {
    const auto found = std::ranges::find_if(threads_, [handle](const Thread& thread) {
        return thread.handle_open && thread.handle == handle;
    });
    return found == threads_.end() ? nullptr : &*found;
}

std::optional<std::uint64_t> GuestThreads::Id(std::uint32_t handle) {
    const auto* thread = handle == kCurrentThreadHandle ? &threads_[current_] : Find(handle);
    return thread ? std::optional{thread->id} : std::nullopt;
}

bool GuestThreads::Close(std::uint32_t handle) {
    auto* thread = Find(handle);
    if (!thread) {
        return false;
    }
    thread->handle_open = false;
    if (thread->state == State::kCreated) {
        thread->state = State::kExited;
    }
    return true;
}

BiwaNsoResult GuestThreads::Create(BiwaCpu& cpu) {
    const auto entry = cpu.x[1];
    const auto argument = cpu.x[2];
    const auto sp = cpu.x[3];
    const auto priority = static_cast<std::uint32_t>(cpu.x[4]);
    const auto core = static_cast<std::int32_t>(cpu.x[5]);
    cpu.x[1] = 0;
    if (entry % 4 != 0 || sp % 16 != 0 || sp < 16 ||
        !memory_.CanAccess(entry, 4, GuestAccess::kExecute) || !memory_.CanAccess(sp - 16, 16, GuestAccess::kWrite)) {
        return Complete(cpu, kResultInvalidPointer);
    }
    if (priority > 63) {
        return Complete(cpu, kInvalidPriority);
    }
    if (core < -2 || core > 3) {
        return Complete(cpu, kInvalidCoreId);
    }
    if (next_handle_ == threads_.front().handle) {
        ++next_handle_;
    }
    if (next_handle_ >= 0x10000) {
        return Complete(cpu, kOutOfHandles);
    }
    // Complete joins before reusing an exited thread's slot and TLR page.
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
    if (free == threads_.end()) {
        try {
            threads_.emplace_back();
            if (!memory_.Map(page, kPageSize, kReadWrite, {}, GuestMemoryType::kThreadLocal)) {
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
        const std::array<std::byte, kPageSize> zero{};
        if (!memory_.Write(page, zero)) {
            return Complete(cpu, kResultInvalidPointer);
        }
    }
    auto& thread = threads_[slot];
    thread = {.id = ++next_id_, .handle = next_handle_++, .handle_open = true, .priority = priority};
    thread.cpu = &thread.storage;
    thread.cpu->pc = entry;
    thread.cpu->sp = sp;
    thread.cpu->x[0] = argument;
    thread.cpu->x[30] = cpu.thread->return_pc;
    thread.cpu->tpidrro_el0 = tlr;
    cpu.x[1] = thread.handle;
    return Complete(cpu, 0);
}

BiwaNsoResult GuestThreads::Wait(BiwaCpu& cpu, const Ipc& ipc) {
    const auto count = static_cast<std::uint32_t>(cpu.x[2]);
    const auto delay = std::bit_cast<std::int64_t>(cpu.x[3]);
    std::array<std::uint32_t, kMaxWaitHandles> handles;
    if (count > handles.size()) {
        return Complete(cpu, kOutOfRange);
    }
    if (count != 0 && !memory_.Read(cpu.x[1], std::as_writable_bytes(std::span(handles).first(count)))) {
        return Complete(cpu, kResultInvalidPointer);
    }
    std::array<std::uint8_t, kMaxWaitHandles> joins{};
    for (std::size_t i = 0; i < count; ++i) {
        if (ipc.IsIdleEvent(handles[i])) {
            joins[i] = kIdleEvent;
            continue;
        }
        const auto target = std::ranges::find_if(threads_, [handle = handles[i]](const Thread& thread) {
            return thread.handle_open && thread.handle == handle;
        });
        if (target == threads_.end()) {
            return Complete(cpu, kResultInvalidHandle);
        }
        joins[i] = static_cast<std::uint8_t>(target - threads_.begin());
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (joins[i] != kIdleEvent && threads_[joins[i]].state == State::kExited) {
            cpu.x[1] = i;
            return Complete(cpu, 0);
        }
    }
    cpu.x[1] = 0;
    if (delay == 0) {
        return Complete(cpu, kTimedOut);
    }
    auto& thread = threads_[current_];
    thread.state = State::kJoin;
    thread.joins = joins;
    thread.join_count = count;
    thread.deadline = Deadline(delay);
    return BIWA_NSO_YIELD;
}

std::optional<std::uint32_t> GuestThreads::ReadWord(std::uint64_t address) const {
    std::uint32_t value = 0;
    if (address % sizeof(value) != 0 || !memory_.CanAccess(address, sizeof(value), GuestAccess::kWrite) ||
        !memory_.Read(address, std::as_writable_bytes(std::span(&value, 1)))) {
        return std::nullopt;
    }
    return value;
}

bool GuestThreads::WriteWord(std::uint64_t address, std::uint32_t value) {
    return memory_.Write(address, std::as_bytes(std::span(&value, 1)));
}

BiwaNsoResult GuestThreads::Lock(BiwaCpu& cpu) {
    const auto owner = static_cast<std::uint32_t>(cpu.x[0]);
    const auto address = cpu.x[1];
    const auto tag = ReadWord(address);
    auto& current = threads_[current_];
    if (!tag) {
        return Complete(cpu, kResultInvalidPointer);
    }
    if (static_cast<std::uint32_t>(cpu.x[2]) != current.handle || (owner == current.handle && *tag == (owner | kWaiters))) {
        return Complete(cpu, kResultInvalidHandle);
    }
    if (*tag != (owner | kWaiters)) {
        return Complete(cpu, 0);
    }
    if (!Find(owner)) {
        return Complete(cpu, kResultInvalidHandle);
    }
    current.state = State::kMutex;
    current.mutex = address;
    current.order = next_order_++;
    return BIWA_NSO_YIELD;
}

void GuestThreads::Wake(Thread& thread, std::uint32_t result) {
    thread.state = State::kRunnable;
    thread.deadline = Clock::time_point::max();
    thread.join_count = 0;
    thread.cpu->x[0] = result;
}

bool GuestThreads::ReleaseMutex(std::uint64_t address) {
    Thread* next = nullptr;
    bool more = false;
    for (auto& thread : threads_) {
        if (thread.state != State::kMutex || thread.mutex != address) {
            continue;
        }
        more |= next != nullptr;
        if (!next || std::tie(thread.priority, thread.order) < std::tie(next->priority, next->order)) {
            next = &thread;
        }
    }
    if (!WriteWord(address, next ? (next->handle | (more ? kWaiters : 0)) : 0)) {
        return false;
    }
    if (next) {
        Wake(*next, 0);
    }
    return true;
}

BiwaNsoResult GuestThreads::WaitCondition(BiwaCpu& cpu) {
    auto& thread = threads_[current_];
    const auto mutex = cpu.x[0];
    const auto condition = cpu.x[1];
    const auto delay = std::bit_cast<std::int64_t>(cpu.x[3]);
    const auto tag = ReadWord(mutex);
    if (!tag || mutex == condition || !ReadWord(condition)) {
        return Complete(cpu, kResultInvalidPointer);
    }
    if (static_cast<std::uint32_t>(cpu.x[2]) != thread.handle || (*tag & ~kWaiters) != thread.handle) {
        return Complete(cpu, kResultInvalidHandle);
    }
    if (!ReleaseMutex(mutex)) {
        return Complete(cpu, kResultInvalidPointer);
    }
    if (delay == 0) {
        return Complete(cpu, kTimedOut);
    }
    if (!WriteWord(condition, 1)) {
        return Complete(cpu, kResultInvalidPointer);
    }
    thread.state = State::kCondition;
    thread.mutex = mutex;
    thread.condition = condition;
    thread.deadline = Deadline(delay);
    thread.order = next_order_++;
    return BIWA_NSO_YIELD;
}

void GuestThreads::SignalCondition(std::uint64_t address, std::int32_t count) {
    if (!ReadWord(address)) {
        return;
    }
    WakeReady();
    while (true) {
        Thread* next = nullptr;
        for (auto& thread : threads_) {
            if (thread.state == State::kCondition && thread.condition == address &&
                (!next || std::tie(thread.priority, thread.order) < std::tie(next->priority, next->order))) {
                next = &thread;
            }
        }
        if (!next) {
            (void)WriteWord(address, 0);
            return;
        }
        if (count == 0) {
            return;
        }
        if (count > 0) {
            --count;
        }
        const auto tag = ReadWord(next->mutex);
        if (!tag || !WriteWord(next->mutex, *tag == 0 ? next->handle : *tag | kWaiters)) {
            Wake(*next, kResultInvalidPointer);
        } else if (*tag == 0) {
            Wake(*next, 0);
        } else {
            next->state = State::kMutex;
            next->deadline = Clock::time_point::max();
            next->order = next_order_++;
        }
    }
}

GuestThreads::Clock::time_point GuestThreads::WakeReady() {
    const auto now = Clock::now();
    auto nearest = Clock::time_point::max();
    for (auto& thread : threads_) {
        if (thread.state == State::kJoin) {
            for (std::size_t i = 0; i < thread.join_count; ++i) {
                if (thread.joins[i] != kIdleEvent && threads_[thread.joins[i]].state == State::kExited) {
                    thread.cpu->x[1] = i;
                    Wake(thread, 0);
                    break;
                }
            }
        }
        if (thread.deadline <= now) {
            if (thread.state == State::kSleeping) {
                thread.state = State::kRunnable;
                thread.deadline = Clock::time_point::max();
            } else {
                Wake(thread, kTimedOut);
            }
        }
        nearest = std::min(nearest, thread.deadline);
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

BiwaNsoResult GuestThreads::Call(BiwaCpu& cpu, std::uint16_t svc, const Ipc& ipc) {
    switch (svc) {
        case 0x08:  // CreateThread
            return Create(cpu);
        case 0x09: {  // StartThread
            auto* thread = Find(static_cast<std::uint32_t>(cpu.x[0]));
            if (!thread) {
                return Complete(cpu, kResultInvalidHandle);
            }
            if (thread->state != State::kCreated) {
                return Complete(cpu, kInvalidState);
            }
            thread->state = State::kRunnable;
            return Complete(cpu, 0);
        }
        case 0x0a:  // ExitThread
            threads_[current_].state = State::kExited;
            return BIWA_NSO_YIELD;
        case 0x0b: {  // SleepThread
            const auto delay = std::bit_cast<std::int64_t>(cpu.x[0]);
            if (delay > 0) {
                auto& thread = threads_[current_];
                thread.state = State::kSleeping;
                thread.deadline = Deadline(delay);
            }
            return BIWA_NSO_YIELD;
        }
        case 0x0c: {  // GetThreadPriority
            const auto handle = static_cast<std::uint32_t>(cpu.x[1]);
            const auto* thread = handle == kCurrentThreadHandle ? &threads_[current_] : Find(handle);
            cpu.x[1] = thread ? thread->priority : 0;
            return Complete(cpu, thread ? 0 : kResultInvalidHandle);
        }
        case 0x18:  // WaitSynchronization
            return Wait(cpu, ipc);
        case 0x1a:  // ArbitrateLock
            return Lock(cpu);
        case 0x1b: {  // ArbitrateUnlock
            const auto address = cpu.x[0];
            const auto tag = ReadWord(address);
            if (!tag) {
                return Complete(cpu, kResultInvalidPointer);
            }
            if ((*tag & ~kWaiters) != threads_[current_].handle) {
                return Complete(cpu, kResultInvalidHandle);
            }
            return Complete(cpu, ReleaseMutex(address) ? 0 : kResultInvalidPointer);
        }
        case 0x1c:  // WaitProcessWideKeyAtomic
            return WaitCondition(cpu);
        case 0x1d:  // SignalProcessWideKey
            SignalCondition(cpu.x[0], static_cast<std::int32_t>(cpu.x[1]));
            return BIWA_NSO_OK;
        default:
            return BIWA_NSO_SUPERVISOR_CALL;
    }
}

}  // namespace biwa::runtime
