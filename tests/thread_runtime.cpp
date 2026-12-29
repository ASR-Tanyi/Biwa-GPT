// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <mutex>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string_view>
#include <thread>
#include <vector>

#include "biwa/runtime/boot.h"
#include "biwa/runtime/mem_access.h"

extern "C" const BiwaNsoProgram biwa_nso_program;

namespace {

using namespace std::chrono_literals;
constexpr std::uint32_t kTimedOut = 0xea01;
constexpr std::uint64_t kWorker = 0x40;
constexpr std::uint64_t kMainHandle = biwa::runtime::kMainThreadHandle;

class BlockingOutput : public std::streambuf {
   public:
    bool WaitForWrite() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 3s, [&] { return entered_; }) && writer_ != std::this_thread::get_id();
    }

    void Release() {
        const std::lock_guard lock(mutex_);
        released_ = true;
        changed_.notify_one();
    }

   protected:
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        if (size != 1 || *data != 'B') {
            return 0;
        }
        std::unique_lock lock(mutex_);
        writer_ = std::this_thread::get_id();
        entered_ = true;
        changed_.notify_one();
        return changed_.wait_for(lock, 3s, [&] { return released_; }) ? size : 0;
    }

   private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread::id writer_;
    bool entered_ = false;
    bool released_ = false;
};

BiwaNsoResult Worker(BiwaCpu* cpu, BiwaNsoContext* context) {
    const auto marker = cpu->x[0];
    cpu->x[2] = 0;
    cpu->x[3] = UINT64_MAX;
    if (biwa_nso_svc(cpu, context, 0x18) != BIWA_NSO_OK || cpu->x[0] != 0xec01) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    if (biwa_nso_svc(cpu, context, 0x10) != BIWA_NSO_OK || cpu->x[0] != 2) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const char message = 'B';
    cpu->x[0] = cpu->tpidrro_el0;
    cpu->x[1] = 1;
    std::uint32_t handle = 0;
    if (!context->write(context->state, cpu->x[0], &message, sizeof(message)) ||
        !context->read(context->state, cpu->tpidrro_el0 + biwa::runtime::kGuestTlrHandleOffset, &handle, sizeof(handle)) ||
        handle < 0x100 || biwa_nso_svc(cpu, context, 0x27) != BIWA_NSO_OK || cpu->x[0] != 0) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    std::uint64_t progress = 0;
    if (!BIWA_MEM_LOAD(context, marker, &progress, sizeof(progress)) || progress != 42) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    // Revisit the same fallback PC on the worker. Both executions must
    // contribute to the process count, with a single coverage entry.
    cpu->x[0] = 0;
    for (unsigned i = 0; i < 2; ++i) {
        cpu->pc = context->base + 0xbc;  // adds x0, x0, #2
        if (biwa_nso_fallback(cpu, context, true) != BIWA_NSO_OK || cpu->x[0] != 2 * (i + 1)) {
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
    }
    return biwa_nso_svc(cpu, context, 0x0a);  // ExitThread
}

bool Join(BiwaCpu* cpu, BiwaNsoContext* context, std::uint32_t handle, std::uint64_t timeout, std::uint32_t expected) {
    const auto buffer = cpu->tpidrro_el0;
    if (!context->write(context->state, buffer, &handle, sizeof(handle))) {
        return false;
    }
    cpu->x[1] = buffer;
    cpu->x[2] = 1;
    cpu->x[3] = timeout;
    return biwa_nso_svc(cpu, context, 0x18) == BIWA_NSO_OK && cpu->x[0] == expected &&
           (expected != 0 || cpu->x[1] == 0);
}

bool CheckTimeout(BiwaCpu* cpu, BiwaNsoContext* context) {
    const auto mutex = cpu->sp - 64;
    const auto condition = mutex + 4;
    const std::uint64_t words = kMainHandle;
    if (!BIWA_MEM_STORE(context, mutex, &words, sizeof(words))) {
        return false;
    }
    // Reject a read-only condition word before releasing the mutex.
    cpu->x[0] = mutex;
    cpu->x[1] = context->base;
    cpu->x[2] = kMainHandle;
    cpu->x[3] = 0;
    std::uint64_t observed = UINT64_MAX;
    if (biwa_nso_svc(cpu, context, 0x1c) != BIWA_NSO_OK || cpu->x[0] == 0 || cpu->x[0] == kTimedOut ||
        !BIWA_MEM_LOAD(context, mutex, &observed, sizeof(observed)) || observed != kMainHandle) {
        return false;
    }
    for (const std::uint64_t delay : {0, 1000000}) {
        if (!BIWA_MEM_STORE(context, mutex, &words, sizeof(words))) {
            return false;
        }
        cpu->x[0] = mutex;
        cpu->x[1] = condition;
        cpu->x[2] = kMainHandle;
        cpu->x[3] = delay;
        if (biwa_nso_svc(cpu, context, 0x1c) != BIWA_NSO_OK || cpu->x[0] != kTimedOut ||
            !BIWA_MEM_LOAD(context, mutex, &observed, sizeof(observed)) || observed != 0) {
            return false;
        }
    }
    return true;
}

BiwaNsoResult Main(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto& output = *static_cast<BlockingOutput*>(context->port_data);
    const auto marker = cpu->sp - 128;
    cpu->x[1] = context->base + kWorker;
    cpu->x[2] = marker;
    cpu->x[3] = cpu->sp - 0x4000;
    cpu->x[4] = 44;
    cpu->x[5] = UINT64_MAX - 1;
    if (biwa_nso_svc(cpu, context, 8) != BIWA_NSO_OK || cpu->x[0] != 0) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const auto handle = static_cast<std::uint32_t>(cpu->x[1]);
    const auto set_affinity = [&](std::uint64_t target, std::int32_t core, std::uint64_t mask, std::uint32_t result) {
        cpu->x[0] = target;
        cpu->x[1] = static_cast<std::uint32_t>(core);
        cpu->x[2] = mask;
        return biwa_nso_svc(cpu, context, 0x0f) == BIWA_NSO_OK && cpu->x[0] == result;
    };
    const auto get_affinity = [&](std::uint64_t target, std::int32_t core, std::uint64_t mask, std::uint32_t result) {
        cpu->x[1] = UINT64_MAX;
        cpu->x[2] = target;
        return biwa_nso_svc(cpu, context, 0x0e) == BIWA_NSO_OK && cpu->x[0] == result &&
               cpu->x[1] == static_cast<std::uint32_t>(core) && cpu->x[2] == mask;
    };
    if (!get_affinity(0, 0, 0, 0xe401) || !get_affinity(biwa::runtime::kCurrentThreadHandle, 0, 1, 0) ||
        !get_affinity(handle, 0, 1, 0) || !set_affinity(handle, -1, 5, 0) || !get_affinity(handle, -1, 5, 0) ||
        !set_affinity(0, 2, 4, 0xe401) || !set_affinity(handle, 2, 8, 0xe201) ||
        !set_affinity(handle, 2, 1, 0xe801) || !set_affinity(handle, 2, 4, 0) ||
        !set_affinity(handle, -3, 1, 0xe801) || !get_affinity(handle, 2, 4, 0) ||
        !get_affinity(biwa::runtime::kCurrentThreadHandle, 0, 1, 0) || !Join(cpu, context, handle, 0, kTimedOut)) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    cpu->x[0] = handle;
    if (biwa_nso_svc(cpu, context, 0x19) != BIWA_NSO_OK || cpu->x[0] != 0) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    cpu->x[0] = handle;
    if (biwa_nso_svc(cpu, context, 9) != BIWA_NSO_OK || cpu->x[0] != 0) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }

    const std::uint64_t progress = 42;
    const bool passed = output.WaitForWrite() && BIWA_MEM_STORE(context, marker, &progress, sizeof(progress));
    output.Release();
    if (!passed || !Join(cpu, context, handle, UINT64_C(5000000000), 0) || !CheckTimeout(cpu, context)) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
}

BiwaNsoResult Park(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto& source = *static_cast<std::stop_source*>(context->port_data);
    std::thread window([&] {
        std::this_thread::sleep_for(20ms);
        source.request_stop();
    });
    cpu->x[0] = UINT64_C(30000000000);
    const auto result = biwa_nso_svc(cpu, context, 0x0b);
    window.join();
    return result;
}

bool CloseWhileLoading(const std::filesystem::path& input, bool fastmem) {
    std::stop_source source;
    const BiwaNsoBlock blocks[] = {{0, Park}};
    auto program = biwa_nso_program;
    program.blocks = blocks;
    program.block_count = std::size(blocks);
    const auto report = biwa::runtime::BootNso(input, program, {
        .port_data = &source, .run_main_initializers = false, .fastmem = fastmem, .window_close = source.get_token(),
    });
    return report && report->result == BIWA_NSO_WINDOW_CLOSED;
}

BiwaNsoResult TimedPark(BiwaCpu* cpu, BiwaNsoContext* context) {
    cpu->x[0] = UINT64_C(1600000000);
    if (biwa_nso_svc(cpu, context, 0x0b) != BIWA_NSO_OK) return BIWA_NSO_HOST_CALLBACK_FAILED;
    return biwa_nso_svc(cpu, context, biwa::runtime::kSvcExitProcess);
}

bool WatchWhileParked(const std::filesystem::path& input, bool fastmem) {
    const BiwaNsoBlock blocks[] = {{0, TimedPark}};
    auto program = biwa_nso_program;
    program.blocks = blocks;
    program.block_count = std::size(blocks);
    std::atomic_size_t frames{17};
    std::ostringstream report;
    const auto boot = biwa::runtime::BootNso(input, program, {
        .run_main_initializers = false,
        .identity = {.thread_handle = static_cast<std::uint32_t>(kMainHandle)},
        .fastmem = fastmem, .diagnostic_output = &report, .frame_counter = &frames, .progress_timeout = 1s,
    });
    return boot && boot->result == BIWA_NSO_SUPERVISOR_CALL && boot->svc == biwa::runtime::kSvcExitProcess &&
           report.view().contains("Progress timeout frame=17") && report.view().contains("thread 0x40 sleep");
}

bool Run(const std::filesystem::path& input, bool fastmem) {
    BlockingOutput blocked;
    std::ostream output(&blocked);
    const BiwaNsoBlock blocks[] = {{0, Main}, {kWorker, Worker}};
    auto program = biwa_nso_program;
    program.blocks = blocks;
    program.block_count = std::size(blocks);
    const auto report = biwa::runtime::BootNso(input, program, {
        .port_data = &blocked, .run_main_initializers = false,
        .identity = {.thread_handle = static_cast<std::uint32_t>(kMainHandle)},
        .debug_output = &output, .fastmem = fastmem,
    });
    if (!report) {
        std::cerr << report.error() << '\n';
    }
    return report && report->result == BIWA_NSO_SUPERVISOR_CALL && report->svc == biwa::runtime::kSvcExitProcess &&
           report->interpreted_instructions == 2 && report->coverage == std::vector<std::uint64_t>{0xbc};
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        return 2;
    }
    const bool fastmem = std::string_view(argv[2]) == "fastmem";
    if (!CloseWhileLoading(argv[1], fastmem)) {
        std::cerr << "Closing while the guest is parked must wake it before another present\n";
        return 1;
    }
    if (!WatchWhileParked(argv[1], fastmem)) {
        std::cerr << "A progress timeout must identify the sleeper and leave the guest running\n";
        return 1;
    }
    if (!Run(argv[1], fastmem)) {
        std::cerr << "Concurrent guest progress during blocked host output or timeout handling failed\n";
        return 1;
    }
    return 0;
}
