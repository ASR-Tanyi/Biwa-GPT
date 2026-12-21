// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/fault_history.h"
#include "biwa/runtime/boot.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <exception>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <random>
#include <set>
#include <span>
#include <utility>

#include "biwa/a64/decoder.h"
#include "biwa/a64/interpreter.h"
#include "biwa/a64/lowering.h"
#include "biwa/lift/module.h"
#include "biwa/nx/storage.h"
#include "checked_memory.h"
#include "horizon_result.h"
#include "ipc.h"
#include "trace.h"
#include "threads.h"

namespace biwa::runtime {
namespace {

using a64::Op;

constexpr std::uint64_t kAddressSpaceSize = UINT64_C(1) << 39;
constexpr std::uint64_t kStackTop = UINT64_C(0x7fff010000);
constexpr std::uint64_t kStackRegionSize = UINT64_C(2) * 1024 * 1024 * 1024;
constexpr std::uint64_t kStackRegionBase = kStackTop - kStackRegionSize;
constexpr std::uint64_t kThreadLocalPage = UINT64_C(0x7fff020000);
constexpr std::uint64_t kPageSize = 4096;
constexpr std::uint64_t kMainThreadLocalOffset = 0x200;
static_assert(kMainThreadLocalOffset + kGuestTlrSize <= kPageSize &&
              kGuestTlrHandleOffset + sizeof(std::uint32_t) <= kGuestTlrSize);
constexpr std::uint64_t kAliasRegionBase = UINT64_C(0x4400000000);
constexpr std::uint64_t kAliasRegionSize = UINT64_C(16) * 1024 * 1024 * 1024;
constexpr std::uint16_t kSvcSetHeapSize = 0x01;
constexpr std::uint16_t kSvcSetMemoryPermission = 0x02;
constexpr std::uint16_t kSvcSetMemoryAttribute = 0x03;
constexpr std::uint16_t kSvcMapMemory = 0x04;
constexpr std::uint16_t kSvcUnmapMemory = 0x05;
constexpr std::uint16_t kSvcQueryMemory = 0x06;
constexpr std::uint16_t kSvcMapSharedMemory = 0x13;
constexpr std::uint16_t kSvcUnmapSharedMemory = 0x14;
constexpr std::uint16_t kSvcCreateTransferMemory = 0x15;
constexpr std::uint16_t kSvcClearEvent = 0x12;
constexpr std::uint16_t kSvcCloseHandle = 0x16;
constexpr std::uint16_t kSvcResetSignal = 0x17;
constexpr std::uint16_t kSvcConnectToNamedPort = 0x1f;
constexpr std::uint16_t kSvcSendSyncRequest = 0x21;
constexpr std::uint16_t kSvcGetProcessId = 0x24;
constexpr std::uint16_t kSvcGetThreadId = 0x25;
constexpr std::uint16_t kSvcOutputDebugString = 0x27;
constexpr std::uint16_t kSvcGetInfo = 0x29;
constexpr std::uint16_t kSvcMapPhysicalMemory = 0x2c;
constexpr std::uint16_t kSvcUnmapPhysicalMemory = 0x2d;
constexpr std::uint32_t kResultInvalidSize = KernelResult(101);
constexpr std::uint32_t kResultInvalidAddress = KernelResult(102);
constexpr std::uint32_t kResultOutOfMemory = KernelResult(104);
constexpr std::uint32_t kResultInvalidCurrentMemory = KernelResult(106);
constexpr std::uint32_t kResultInvalidNewMemoryPermission = KernelResult(108);
constexpr std::uint32_t kResultInvalidMemoryRegion = KernelResult(110);
constexpr std::uint32_t kResultInvalidCombination = KernelResult(116);
constexpr std::uint32_t kResultInvalidEnumValue = KernelResult(120);
constexpr std::uint32_t kResultInvalidState = KernelResult(125);
constexpr std::uint32_t kResultLimitReached = KernelResult(132);
constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;

struct Execution {
    GuestMemory& memory;
    const BootOptions& options;
    std::uint64_t total_memory;
    Ipc ipc;
    GuestTrace trace;
    BiwaNsoControl control;
    std::mutex state_mutex;
    std::map<std::uint64_t, std::set<std::uint64_t>> coverage;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> samples;
    std::size_t interpreted = 0;
    std::chrono::steady_clock::time_point counter_start = std::chrono::steady_clock::now();
    std::int64_t clock_epoch = std::chrono::floor<std::chrono::seconds>(
        std::chrono::system_clock::now()).time_since_epoch().count();
    std::optional<std::array<std::uint64_t, 4>> entropy;
    struct Stop {
        BiwaCpu cpu;
        BiwaNsoResult result;
        std::uint64_t fault_address;
        std::uint16_t svc;
        bool diagnosed;
    };
    std::optional<Stop> worker_stop;
    std::exception_ptr worker_error;
    GuestThreads threads;
    std::unique_ptr<FaultHistory> history = std::getenv("BIWA_FAULT_HISTORY") ? std::make_unique<FaultHistory>() : nullptr;
};

// Boot maps NSO text RX after patching. No guest service changes or
// unmaps it. Keep decode results local to this run and dispatch thread.
struct CachedInstruction {
    std::uint64_t pc = UINT64_MAX;
    std::uint32_t word = 0;
    std::optional<Op> op;
    bool covered = false;
    bool lifecycle = false;
};

struct DispatchState {
    Execution& execution;
    const BiwaCpu* owner;
    bool diagnosed = false;
    std::size_t interpreted = 0;
    using Cache = std::array<CachedInstruction, 4096>;
    std::unique_ptr<Cache> cache{};
};

DispatchState& Dispatch(void* state) { return *static_cast<DispatchState*>(state); }
Execution& Process(void* state) { return Dispatch(state).execution; }

BiwaCpu* Reschedule(void* state, BiwaCpu* cpu, bool returned) {
    return Process(state).threads.Schedule(*cpu, returned);
}

std::uint64_t ReadCounter(void* state) {
    using namespace std::chrono;
    using GuestTicks = duration<std::uint64_t, std::ratio<1, SEM_CNTFRQ_EL0>>;
    return duration_cast<GuestTicks>(steady_clock::now() - Process(state).counter_start).count();
}

bool ReadGuest(void* state, std::uint64_t address, void* out, std::size_t size) {
    return Process(state).memory.Read(address, {static_cast<std::byte*>(out), size});
}

bool WriteGuest(void* state, std::uint64_t address, const void* data, std::size_t size) {
    return Process(state).memory.Write(address, {static_cast<const std::byte*>(data), size});
}

bool ProbeGuest(void* state, std::uint64_t address, std::size_t size, bool writable) {
    const auto access = writable ? GuestAccess::kWrite : GuestAccess::kRead;
    return Process(state).memory.CanAccess(address, size, access);
}

bool CacheFastmem(void* state, std::uint64_t address, std::size_t size, bool writable) {
    return Process(state).memory.CacheFastmem(address, size, writable);
}

void EnterFastmem(void* state) { Process(state).memory.EnterFastmem(); }
void LeaveFastmem(void* state, std::uint64_t address, std::size_t written) {
    Process(state).memory.LeaveFastmem(address, written);
}

bool ReadOrdered(void* state, std::uint64_t address, void* out, std::size_t size) {
    return Process(state).memory.ReadOrdered(address, {static_cast<std::byte*>(out), size});
}

bool WriteOrdered(void* state, std::uint64_t address, const void* data, std::size_t size) {
    return Process(state).memory.WriteOrdered(address, {static_cast<const std::byte*>(data), size});
}

bool ReadExclusive(void* state, std::uint64_t address, void* out, std::size_t size) {
    return Process(state).memory.ReadExclusive(address, {static_cast<std::byte*>(out), size}, Dispatch(state).owner);
}

bool WriteExclusive(void* state, std::uint64_t address, const void* data, std::size_t size, bool* stored) {
    return Process(state).memory.WriteExclusive(
        address, {static_cast<const std::byte*>(data), size}, *stored, Dispatch(state).owner);
}

void ClearExclusive(void* state) { Process(state).memory.ClearExclusive(Dispatch(state).owner); }

// Horizon's 64-bit MemoryInfo output buffer. No IPC or device reference counts are modeled yet.
struct SvcMemoryInfo {
    std::uint64_t address;
    std::uint64_t size;
    std::uint32_t type;
    std::uint32_t attributes = 0;
    std::uint32_t permissions;
    std::uint32_t ipc_refcount = 0;
    std::uint32_t device_refcount = 0;
    std::uint32_t padding = 0;
};
static_assert(sizeof(SvcMemoryInfo) == 0x28);
static_assert(offsetof(SvcMemoryInfo, permissions) == 0x18);

BiwaNsoResult SetHeapSize(BiwaCpu& cpu, GuestMemory& memory) {
    const auto size = cpu.x[1];
    cpu.x[1] = 0;
    if (size > kMaxHeapSize || size % kHeapGranularity != 0) {
        cpu.x[0] = kResultInvalidSize;
    } else if (auto base = memory.ResizeHeap(size)) {
        cpu.x[0] = 0;
        cpu.x[1] = *base;
    } else {
        cpu.x[0] = kResultOutOfMemory;
    }
    return BIWA_NSO_OK;
}

std::uint32_t MapStack(const BiwaCpu& cpu, GuestMemory& memory, bool unmap) {
    const auto destination = cpu.x[0];
    const auto source = cpu.x[1];
    const auto size = cpu.x[2];
    if ((source | destination) % kPageSize != 0) {
        return kResultInvalidAddress;
    }
    if (size == 0 || size % kPageSize != 0) {
        return kResultInvalidSize;
    }
    if (!nx::RangeFits(source, size, kAddressSpaceSize) || size > UINT64_MAX - destination) {
        return kResultInvalidCurrentMemory;
    }
    if (destination < kStackRegionBase || !nx::RangeFits(destination, size, kStackTop)) {
        return kResultInvalidMemoryRegion;
    }
    if (unmap) {
        return memory.UnmapStack(destination, source, size) ? 0 : kResultInvalidCurrentMemory;
    }
    switch (memory.MapStack(destination, source, size)) {
        case GuestProtectionResult::kOk: return 0;
        case GuestProtectionResult::kInvalidRange: return kResultInvalidCurrentMemory;
        case GuestProtectionResult::kOutOfMemory: return kResultOutOfMemory;
    }
    return kResultInvalidCurrentMemory;
}

std::uint32_t MapPhysical(const BiwaCpu& cpu, Execution& execution, bool unmap) {
    const auto address = cpu.x[0];
    const auto size = cpu.x[1];
    if (address % kPageSize != 0) {
        return kResultInvalidAddress;
    }
    if (size == 0 || size % kPageSize != 0) {
        return kResultInvalidSize;
    }
    if (execution.options.system_resource_size == 0) {
        return kResultInvalidState;
    }
    if (address < kAliasRegionBase || !nx::RangeFits(address - kAliasRegionBase, size, kAliasRegionSize)) {
        return kResultInvalidMemoryRegion;
    }
    const auto result = unmap ? execution.memory.UnmapPhysical(address, size)
                              : execution.memory.MapPhysical(address, size);
    switch (result) {
        case GuestPhysicalResult::kOk: return 0;
        case GuestPhysicalResult::kInvalidRange: return kResultInvalidCurrentMemory;
        case GuestPhysicalResult::kLimitReached: return kResultLimitReached;
        case GuestPhysicalResult::kOutOfMemory: return kResultOutOfMemory;
    }
    return kResultInvalidCurrentMemory;
}

BiwaNsoResult QueryMemory(BiwaCpu& cpu, GuestMemory& memory) {
    const auto mapping = memory.Query(cpu.x[2]);
    const SvcMemoryInfo output{
        .address = mapping.address, .size = mapping.size, .type = static_cast<std::uint32_t>(mapping.type),
        .attributes = mapping.attributes,
        .permissions = static_cast<std::uint32_t>(mapping.access),
    };
    const bool written = memory.Write(cpu.x[0], std::as_bytes(std::span(&output, 1)));
    cpu.x[0] = written ? 0 : kResultInvalidPointer;
    cpu.x[1] = 0;  // PageInfo.
    return BIWA_NSO_OK;
}

std::uint32_t SetMemoryProtection(const BiwaCpu& cpu, GuestMemory& memory, bool attribute) {
    const auto address = cpu.x[0];
    const auto size = cpu.x[1];
    const auto value = static_cast<std::uint32_t>(cpu.x[2]);
    if (address % kBootStackPageSize != 0) {
        return kResultInvalidAddress;
    }
    if (size == 0 || size % kBootStackPageSize != 0) {
        return kResultInvalidSize;
    }
    if (address >= kAddressSpaceSize || size > kAddressSpaceSize - address ||
        !std::in_range<std::size_t>(size)) {
        return kResultInvalidCurrentMemory;
    }
    std::optional<GuestAccess> access;
    bool lock = false;
    if (attribute && value == kUncached) {
        const auto attrs = static_cast<std::uint32_t>(cpu.x[3]);
        if (attrs & ~kUncached) return kResultInvalidCombination;
        switch (memory.SetHeapUncached(address, static_cast<std::size_t>(size), attrs != 0)) {
            case GuestProtectionResult::kOk: return 0;
            case GuestProtectionResult::kInvalidRange: return kResultInvalidCurrentMemory;
            case GuestProtectionResult::kOutOfMemory: return kResultOutOfMemory;
        }
    }
    if (attribute) {
        const auto mask = value;
        const auto attrs = static_cast<std::uint32_t>(cpu.x[3]);
        if ((mask & ~kPermissionLocked) != 0 || attrs != mask) {
            return kResultInvalidCombination;
        }
        lock = (attrs & kPermissionLocked) != 0;
    } else {
        if (value != 0 && value != 1 && value != 3) {
            return kResultInvalidNewMemoryPermission;
        }
        access = static_cast<GuestAccess>(value);
    }
    switch (memory.UpdateCodeDataProtection(address, static_cast<std::size_t>(size), access, lock)) {
        case GuestProtectionResult::kOk: return 0;
        case GuestProtectionResult::kInvalidRange: return kResultInvalidCurrentMemory;
        case GuestProtectionResult::kOutOfMemory: return kResultOutOfMemory;
    }
    return kResultInvalidCurrentMemory;
}

std::uint32_t OutputDebugString(const GuestMemory& memory, std::ostream* output, std::uint64_t address,
                                std::uint64_t size) {
    if (size == 0) {
        return 0;
    }
    if (address >= kAddressSpaceSize || size > kAddressSpaceSize - address) {
        return kResultInvalidCurrentMemory;
    }
    if (!std::in_range<std::size_t>(size) ||
        !memory.CanAccess(address, static_cast<std::size_t>(size), GuestAccess::kRead)) {
        return kResultInvalidPointer;
    }
    if (output != nullptr) {
        std::array<char, 4096> buffer;
        while (size != 0) {
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size, buffer.size()));
            if (!memory.Read(address, std::as_writable_bytes(std::span(buffer).first(count)))) {
                return kResultInvalidPointer;
            }
            if (!output->write(buffer.data(), static_cast<std::streamsize>(count))) {
                break;
            }
            address += count;
            size -= count;
        }
    }
    return 0;
}

enum class InfoType : std::uint32_t {
    kCoreMask = 0,
    kAliasRegionAddress = 2,
    kAliasRegionSize = 3,
    kHeapRegionAddress = 4,
    kHeapRegionSize = 5,
    kTotalMemorySize = 6,
    kUsedMemorySize = 7,
    kRandomEntropy = 11,
    kAslrRegionAddress = 12,
    kAslrRegionSize = 13,
    kStackRegionAddress = 14,
    kStackRegionSize = 15,
    kSystemResourceSizeTotal = 16,
    kSystemResourceSizeUsed = 17,
    kProgramId = 18,
    kTotalNonSystemMemorySize = 21,
    kUsedNonSystemMemorySize = 22,
    kAliasRegionExtraSize = 28,
};

std::optional<std::uint64_t> ProcessInfoValue(InfoType type, const Execution& execution) {
    switch (type) {
        case InfoType::kCoreMask:
            return kGuestApplicationCoreMask;
        case InfoType::kAliasRegionAddress:
            return execution.options.system_resource_size ? kAliasRegionBase : 0;
        case InfoType::kAliasRegionSize:
            return execution.options.system_resource_size ? kAliasRegionSize : 0;
        case InfoType::kAliasRegionExtraSize:
        case InfoType::kAslrRegionAddress:
        case InfoType::kSystemResourceSizeUsed:  // Host mapping metadata has no guest physical backing.
            return 0;
        case InfoType::kSystemResourceSizeTotal:
            return execution.options.system_resource_size;
        case InfoType::kHeapRegionAddress:
            return execution.options.heap_base;
        case InfoType::kHeapRegionSize:
            return execution.options.heap_capacity;
        case InfoType::kTotalMemorySize:
            return execution.total_memory + execution.options.system_resource_size;
        case InfoType::kTotalNonSystemMemorySize:
            return execution.total_memory;
        case InfoType::kUsedMemorySize:
            return execution.memory.AccessibleBytes() + execution.options.system_resource_size;
        case InfoType::kUsedNonSystemMemorySize:
            return execution.memory.AccessibleBytes();
        case InfoType::kAslrRegionSize:
            return kAddressSpaceSize;
        case InfoType::kStackRegionAddress:
            return kStackRegionBase;
        case InfoType::kStackRegionSize:
            return kStackRegionSize;
        case InfoType::kProgramId:
            return execution.options.identity.program_id;
        case InfoType::kRandomEntropy:
            break;
    }
    return std::nullopt;
}

BiwaNsoResult GetInfo(BiwaCpu& cpu, Execution& execution) {
    const auto type = static_cast<InfoType>(cpu.x[1]);
    const auto handle = static_cast<std::uint32_t>(cpu.x[2]);
    cpu.x[1] = 0;
    if (type == InfoType::kRandomEntropy) {
        const auto index = cpu.x[3];
        if (handle != 0) {
            cpu.x[0] = kResultInvalidHandle;
        } else if (index >= 4) {
            cpu.x[0] = kResultInvalidCombination;
        } else {
            const std::lock_guard lock(execution.state_mutex);
            if (!execution.entropy) {
                std::random_device random;
                std::uniform_int_distribution<std::uint64_t> word;
                std::array<std::uint64_t, 4> entropy;
                for (auto& value : entropy) {
                    value = word(random);
                }
                execution.entropy = entropy;
            }
            cpu.x[0] = 0;
            cpu.x[1] = (*execution.entropy)[index];
        }
        return BIWA_NSO_OK;
    }
    const auto value = ProcessInfoValue(type, execution);
    if (!value) {
        cpu.x[0] = kResultInvalidEnumValue;
    } else if (cpu.x[3] != 0) {
        cpu.x[0] = kResultInvalidCombination;
    } else if (handle != kCurrentProcessHandle) {
        cpu.x[0] = kResultInvalidHandle;
    } else {
        cpu.x[0] = 0;
        cpu.x[1] = *value;
    }
    return BIWA_NSO_OK;
}

// time:u publishes double-buffered clock contexts. The snapshot stays valid as guest CNT[P]CT advances.
struct SteadyClockContext {
    std::int64_t offset;
    std::array<std::uint64_t, 2> source;
};

struct SystemClockContext {
    std::int64_t epoch;
    SteadyClockContext timestamp;
};

template <typename T>
struct TimeRecord {
    std::uint32_t index = 0;
    std::uint32_t reserved = 0;
    std::array<T, 2> value;
};

struct TimeSnapshot {
    TimeRecord<SteadyClockContext> steady;
    TimeRecord<SystemClockContext> local;
    TimeRecord<SystemClockContext> network;
};

static_assert(sizeof(TimeSnapshot) == 0xc8 && offsetof(TimeSnapshot, local) == 0x38 &&
              offsetof(TimeSnapshot, network) == 0x80);

std::uint32_t MapSharedMemory(const BiwaCpu& cpu, Execution& execution, bool unmap) {
    const auto service = execution.ipc.SharedMemory(static_cast<std::uint32_t>(cpu.x[0]));
    if (!service) {
        return kResultInvalidHandle;
    }
    const auto address = cpu.x[1];
    const auto size = cpu.x[2];
    if (address == 0 || address % kPageSize != 0) {
        return kResultInvalidAddress;
    }
    const auto is_time = *service == IpcService::kTimeSharedMemory;
    const auto is_font = *service == IpcService::kFontSharedMemory;
    const auto expected_size = is_font ? kFontSharedMemorySize : is_time ? kTimeSharedMemorySize : kHidSharedMemorySize;
    if (size != expected_size) {
        return kResultInvalidSize;
    }
    if (!unmap && static_cast<std::uint32_t>(cpu.x[3]) != static_cast<std::uint32_t>(GuestAccess::kRead)) {
        return kResultInvalidNewMemoryPermission;
    }
    if (is_font) {
        return execution.ipc.MapFontMemory(execution.memory, address, unmap);
    }
    if (!is_time) {
        return execution.ipc.MapHidMemory(execution.memory, address, unmap);
    }
    if (unmap) {
        return execution.memory.Unmap(address, size, GuestMemoryType::kShared) ? 0 : kResultInvalidCurrentMemory;
    }
    const SteadyClockContext steady{0, {static_cast<std::uint64_t>(execution.clock_epoch),
                                        static_cast<std::uint64_t>(execution.counter_start.time_since_epoch().count())}};
    const SystemClockContext clock{execution.clock_epoch, steady};
    const TimeSnapshot snapshot{.steady = {.value = {steady, steady}}, .local = {.value = {clock, clock}},
                                .network = {.value = {clock, clock}}};
    const auto initial = std::as_bytes(std::span(&snapshot, 1));
    const auto mapped = execution.memory.Map(address, size, GuestAccess::kRead, initial, GuestMemoryType::kShared);
    return mapped ? 0 : kResultInvalidCurrentMemory;
}

BiwaNsoResult HandleSvc(BiwaCpu* cpu, DispatchState& state, std::uint16_t number) {
    auto& execution = state.execution;
    const auto& identity = execution.options.identity;
    const auto handle = static_cast<std::uint32_t>(cpu->x[1]);
    switch (number) {
        case kSvcSetHeapSize:
            return SetHeapSize(*cpu, execution.memory);
        case kSvcSetMemoryPermission:
        case kSvcSetMemoryAttribute:
            cpu->x[0] = SetMemoryProtection(*cpu, execution.memory, number == kSvcSetMemoryAttribute);
            return BIWA_NSO_OK;
        case kSvcMapMemory:
        case kSvcUnmapMemory:
            cpu->x[0] = MapStack(*cpu, execution.memory, number == kSvcUnmapMemory);
            return BIWA_NSO_OK;
        case kSvcQueryMemory:
            return QueryMemory(*cpu, execution.memory);
        case kSvcMapSharedMemory:
        case kSvcUnmapSharedMemory:
            cpu->x[0] = MapSharedMemory(*cpu, execution, number == kSvcUnmapSharedMemory);
            return BIWA_NSO_OK;
        case kSvcCreateTransferMemory: {
            const auto transfer = execution.ipc.CreateTransferMemory(execution.memory, cpu->x[1], cpu->x[2],
                                                                       static_cast<std::uint32_t>(cpu->x[3]));
            cpu->x[0] = transfer.result;
            cpu->x[1] = transfer.handle;
            return BIWA_NSO_OK;
        }
        case kSvcCloseHandle: {
            const auto closing = static_cast<std::uint32_t>(cpu->x[0]);
            const bool closed = execution.threads.Close(closing) || execution.ipc.CloseHandle(closing);
            cpu->x[0] = closed ? 0 : kResultInvalidHandle;
            return BIWA_NSO_OK;
        }
        case kSvcClearEvent:
        case kSvcResetSignal:
            cpu->x[0] = execution.ipc.ClearEvent(static_cast<std::uint32_t>(cpu->x[0]), number == kSvcResetSignal);
            return BIWA_NSO_OK;
        case kSvcConnectToNamedPort: {
            const auto connection = execution.ipc.ConnectToNamedPort(execution.memory, cpu->x[1]);
            cpu->x[0] = connection.result;
            cpu->x[1] = connection.handle;
            return BIWA_NSO_OK;
        }
        case kSvcSendSyncRequest: {
            const auto session = static_cast<std::uint32_t>(cpu->x[0]);
            const bool observe = execution.trace.enabled() || execution.options.strict_ipc;
            IpcCall call{};
            const auto result = execution.ipc.SendSyncRequest(execution.memory, session, cpu->tpidrro_el0,
                                                               &call);
            cpu->x[0] = result;
            FaultHistory::Add(call.service.starts_with("aud") ? FaultHistory::Audio : FaultHistory::Ipc,
                              call.service, *cpu, session, call.command.value_or(UINT32_MAX), result, call.result.value_or(0));
            if (call.event_schedule_changed) {
                execution.threads.RefreshEventWaits();
            }
            if (observe) {
                const auto issue = call.Issue(result);
                execution.trace.Ipc(*cpu, number, session, call, result, issue);
                if (execution.options.strict_ipc && !issue.empty() && issue != "invalid_request") {
                    state.diagnosed = true;
                    return BIWA_NSO_HOST_CALLBACK_FAILED;
                }
            }
            return BIWA_NSO_OK;
        }
        case kSvcGetProcessId: {
            const bool valid = handle == kCurrentProcessHandle || execution.threads.Id(*cpu, handle).has_value();
            cpu->x[0] = valid ? 0 : kResultInvalidHandle;
            cpu->x[1] = valid ? identity.process_id : 0;
            return BIWA_NSO_OK;
        }
        case kSvcGetThreadId: {
            const auto id = execution.threads.Id(*cpu, handle);
            cpu->x[0] = id ? 0 : kResultInvalidHandle;
            cpu->x[1] = id.value_or(0);
            return BIWA_NSO_OK;
        }
        case kSvcBreak:
            // Notification-only breaks resume when there is no guest debugger attached.
            return (cpu->x[0] & UINT32_C(0x80000000)) != 0 ? BIWA_NSO_OK : BIWA_NSO_SUPERVISOR_CALL;
        case kSvcOutputDebugString: {
            const std::lock_guard lock(execution.trace.DebugMutex());
            cpu->x[0] = OutputDebugString(execution.memory, execution.options.debug_output, cpu->x[0], cpu->x[1]);
            return BIWA_NSO_OK;
        }
        case kSvcGetInfo:
            return GetInfo(*cpu, execution);
        case kSvcMapPhysicalMemory:
        case kSvcUnmapPhysicalMemory:
            cpu->x[0] = MapPhysical(*cpu, execution, number == kSvcUnmapPhysicalMemory);
            return BIWA_NSO_OK;
        default:
            return execution.threads.Call(*cpu, number);
    }
}

BiwaNsoResult SupervisorCall(BiwaCpu* cpu, BiwaNsoContext* context, std::uint16_t number) {
    auto& state = Dispatch(context->state);
    auto& trace = state.execution.trace;
    std::array<std::uint64_t, 6> arguments{};
    if (trace.recording() || ((number == kSvcGetInfo || number == kSvcBreak) && trace.enabled())) {
        std::copy_n(cpu->x, arguments.size(), arguments.begin());
    }
    if (trace.recording() && number == 0x18) {  // WaitSynchronization can block indefinitely.
        trace.Svc(*cpu, number, arguments, std::nullopt);
    }
    FaultHistory::Add(FaultHistory::Svc, "svc", *cpu, number, cpu->x[0], cpu->x[1], cpu->x[3]);
    const auto result = HandleSvc(cpu, state, number);
    FaultHistory::Add(FaultHistory::Svc, "return", *cpu, number, cpu->x[0], cpu->x[1], result);
    trace.Svc(*cpu, number, arguments, result);
    if (result == BIWA_NSO_SUPERVISOR_CALL) {
        state.diagnosed = true;
    }
    return result;
}

bool PublishNpad(void* state, const BiwaPadState* pad) {
    auto& execution = Process(state);
    return execution.ipc.SampleNpad(execution.memory, ReadCounter(state), *pad);
}

void TraceModuleEntry(const BiwaCpu* cpu, BiwaNsoContext* context) {
    Process(context->state).trace.EnterModule(*cpu);
}

void TraceNvn(const BiwaCpu* cpu, BiwaNsoContext* context, const char* procedure, const char* issue, bool lookup) {
    auto& state = Dispatch(context->state);
    state.execution.trace.Nvn(*cpu, *context, procedure, issue, lookup);
    if (issue && !lookup) {
        state.diagnosed = true;
    }
}

bool IsControlStep(Op op) {
    switch (op) {
        case Op::B_uncond:
        case Op::BL:
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
        case Op::TBZ:
        case Op::TBNZ:
        case Op::BR:
        case Op::BLR:
        case Op::RET:
            return true;
        default:
            return false;
    }
}

BiwaNsoResult StepChecked(BiwaCpu& cpu, BiwaNsoContext& context, std::uint32_t word, std::optional<Op> op) {
    if (word == 0xd503201f) {  // NOP
        cpu.pc += 4;
        return BIWA_NSO_OK;
    }
    if (!op) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    if (op == Op::SVC) {
        return biwa_nso_svc(&cpu, &context, static_cast<std::uint16_t>(a64::Field(*op, word, 'i')));
    }
    if (a64::IsCheckedMemory(*op)) {
        const auto result = CheckedLoadStore(&cpu, &context, word, *op);
        if (result == BIWA_NSO_OK) {
            cpu.pc += 4;
        }
        return result;
    }
    if (*op == Op::MRS && a64::ReadsSystemCounter(word)) {
        if (!biwa_nso_read_counter(&cpu, &context, word & 31)) {
            return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
        }
        cpu.pc += 4;
        return BIWA_NSO_OK;
    }
    // The original interpreter can access host memory. Only delegate control flow.
    if (IsControlStep(*op)) {
        return a64::Step(cpu, word) == a64::StepResult::kOk ? BIWA_NSO_OK : BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    a64::RegisterBackend backend{&cpu};
    if (a64::LowerRegisters(backend, *op, word, cpu.pc) != a64::Lowered::kDone) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
    cpu.pc += 4;
    return BIWA_NSO_OK;
}

BiwaNsoResult Fallback(BiwaCpu* cpu, BiwaNsoContext* context, bool new_entry) {
    auto& state = Dispatch(context->state);
    if (!state.cache) {
        state.cache = std::make_unique<DispatchState::Cache>();
    }
    const auto pc = cpu->pc;
    auto& entry = (*state.cache)[(pc / 4) % state.cache->size()];
    if (entry.pc != pc) {
        std::uint32_t word;
        if (!state.execution.memory.Fetch(pc, word)) {
            context->fault_address = pc;
            return BIWA_NSO_MEMORY_FAULT;
        }
        entry = {.pc = pc, .word = word, .op = a64::Decode(word)};
        if (state.execution.history) {
            const auto site = pc - context->base;
            entry.lifecycle = (site == 0x1a478 && word == 0x940cb6ba) ||
                (site == 0x1db40 && word == 0xa9ba7bfd) || (site == 0x1e0ec && word == 0xb9011e74) ||
                (site == 0x1d250 && word == 0xd63f0100) || (site == 0x1d284 && word == 0x940cab77) ||
                (site == 0x4ff28 && word == 0x34000080) ||
                (site == 0x52090 && word == 0xd10303ff) || (site == 0x52140 && word == 0xb9406268) ||
                (site == 0x52554 && word == 0xf94003e0) || (site == 0x5296c && word == 0xf94007f4) ||
                (site == 0x52a58 && word == 0x940bd546) || (site == 0x52a64 && word == 0xf900027f);
        }
    }
    if (entry.lifecycle && pc - context->base < 0x40000) {
        const auto site = pc - context->base;
        const auto obj = cpu->x[site == 0x1a478 ? 20 : site == 0x1db40 ? 0 : 19];
        uint64_t state_pair=0;
        context->read(context->state,obj+0x11c,&state_pair,8);
        uint64_t args=cpu->x[1];
        if (site == 0x1a478) args = (cpu->x[22] << 32) | (uint32_t)cpu->x[21];
        if (site == 0x1e0ec) args = cpu->x[20];
        if (site == 0x1d250) args = (cpu->x[2] << 32) | (uint32_t)cpu->x[3];
        FaultHistory::Add(FaultHistory::Movie,"command",*cpu,site,obj,state_pair,args);
        if (site == 0x1a478) {
            uint64_t fp=cpu->x[29], stack[4]{};
            for (auto& v:stack) {
                uint64_t pair[2]{};
                if (!context->read(context->state,fp,pair,16)) break;
                fp=pair[0];
                v=pair[1]-context->base;
            }
            FaultHistory::Add(FaultHistory::Movie,"caller",*cpu,stack[0],stack[1],stack[2],stack[3]);
        }
    } else if (entry.lifecycle) {
        const auto site = pc - context->base;
        const auto obj = cpu->x[site == 0x4ff28 ? 25 : site == 0x52090 ? 0 : 19];
        std::array<uint64_t,2> head{};
        uint64_t sem=0;
        context->read(context->state,obj,head.data(),16);
        context->read(context->state,obj+0x4c58,&sem,8);
        FaultHistory::Add(FaultHistory::Movie,"movie",*cpu,site,obj,head[1],sem);
        FaultHistory::Add(FaultHistory::Movie,"movie-state",*cpu,head[0],cpu->x[0],cpu->sp,cpu->x[20]);
    }
    const auto result = StepChecked(*cpu, *context, entry.word, entry.op);
    if (result == BIWA_NSO_OK || result == BIWA_NSO_SUPERVISOR_CALL) {
        ++state.interpreted;
        if (state.execution.options.fallback_profile && state.interpreted % 4093 == 0) {
            const std::lock_guard lock(state.execution.state_mutex);
            ++state.execution.samples[{context->base, pc - context->base}];
        }
        // A fallthrough instruction can become a branch target later.
        if (new_entry && !entry.covered && state.execution.options.collect_coverage) {
            const std::lock_guard lock(state.execution.state_mutex);
            state.execution.coverage[context->base].insert(pc - context->base);
            entry.covered = true;
        }
    }
    return result;
}

BiwaNsoContext MakeContext(DispatchState& state, std::uint64_t base) {
    auto& execution = state.execution;
    const auto& options = execution.options;
    return {
        .base = base, .state = &state, .read = ReadGuest, .write = WriteGuest, .fallback = Fallback,
        .port_data = options.port_data,
        .thunk_base = options.thunk_base, .thunks = options.thunks.data(), .thunk_count = options.thunks.size(),
        .probe = ProbeGuest, .read_exclusive = ReadExclusive, .write_exclusive = WriteExclusive,
        .supervisor_call = SupervisorCall, .read_counter = ReadCounter,
        .reschedule = options.cooperative_threads ? Reschedule : nullptr,
        .fastmem = execution.memory.Fastmem(), .resolve_fastmem = CacheFastmem,
        .enter_fastmem = options.cooperative_threads ? nullptr : EnterFastmem,
        .leave_fastmem = options.cooperative_threads ? nullptr : LeaveFastmem,
        .read_ordered = ReadOrdered, .write_ordered = WriteOrdered, .clear_exclusive = ClearExclusive,
        .control = options.cooperative_threads ? nullptr : &execution.control,
        .trace_module_entry = execution.trace.recording() ? TraceModuleEntry : nullptr,
        .trace_nvn = execution.trace.enabled() ? TraceNvn : nullptr,
        .producer_crop = [](void* state, std::uint32_t slot) { return Process(state).ipc.ProducerCrop(slot); },
        .publish_npad = PublishNpad,
        .trace_nvn_calls = execution.trace.recording(),
    };
}

struct LoadedImage {
    std::string_view name;
    std::uint64_t base;
    const BiwaNsoProgram* program;
    lift::Module module;
    bool run_initializers;
};

struct LoadedProcess {
    GuestMemory memory;
    std::vector<BiwaNsoLoadedModule> modules;
    std::vector<std::uint64_t> initializers;
    std::size_t entry_module = 0;
    std::vector<TraceModule> trace_modules;
};

struct Export {
    const LoadedImage* image;
    const lift::Symbol* symbol;
};

using Exports = std::map<std::string_view, Export>;
using ImportSlots = std::map<std::string_view, std::uint64_t>;

Result<ImportSlots> ReserveThunks(GuestMemory& memory, const BootOptions& options) {
    if (!options.thunks.empty()) {
        if (options.thunk_base == 0 || options.thunk_base % 4 != 0 ||
            options.thunks.size() > (UINT64_MAX - options.thunk_base) / 4) {
            return Fail(Errc::kInvalidArgument, "invalid guest thunk range");
        }
        BIWA_RETURN_IF_ERROR(memory.Map(options.thunk_base, options.thunks.size() * 4, GuestAccess::kNone, {},
                                        GuestMemoryType::kReserved));
    }
    ImportSlots slots;
    for (const auto& [name, index] : options.imports) {
        if (name.empty() || name.find('\0') != std::string_view::npos ||
            index >= options.thunks.size() || !options.thunks[index]) {
            return Fail(Errc::kInvalidArgument, "invalid guest import binding");
        }
        if (!slots.try_emplace(name, options.thunk_base + index * 4).second) {
            return Failf(Errc::kInvalidArgument, "duplicate guest import binding '{}'", name);
        }
    }
    return slots;
}

bool IsExport(const lift::Symbol& symbol) {
    return symbol.defined && !symbol.name.empty() &&
           (symbol.binding == lift::kBindingGlobal || symbol.binding == lift::kBindingWeak) &&
           (symbol.visibility == lift::kVisibilityDefault || symbol.visibility == lift::kVisibilityProtected) &&
           (symbol.type == lift::kSymbolNoType || symbol.type == lift::kSymbolFunction || symbol.type == lift::kSymbolObject);
}

Result<std::uint64_t> DefinitionAddress(const LoadedImage& image, const lift::Symbol& symbol) {
    if (symbol.section == lift::kAbsoluteSection) {
        return symbol.value;
    }
    if (symbol.section >= lift::kFirstSpecialSection || symbol.value > image.module.zero_fill.end) {
        return Failf(Errc::kUnsupported, "invalid definition for '{}' in {}", symbol.name, image.name);
    }
    return image.base + symbol.value;
}

Result<std::uint64_t> RelocationValue(const LoadedImage& image, const lift::Relocation& relocation,
                                      const ImportSlots& imports, const Exports& exports) {
    const auto addend = static_cast<std::uint64_t>(relocation.addend);
    switch (relocation.type) {
        case lift::kRelocRelative:
            if (relocation.symbol != 0) {
                return Fail(Errc::kCorrupt, "invalid relative relocation symbol");
            }
            if ((relocation.addend < 0 && (UINT64_C(0) - addend) > image.base) ||
                (relocation.addend >= 0 && addend > UINT64_MAX - image.base)) {
                return Failf(Errc::kCorrupt, "relative relocation overflows at {}+{:#x}", image.name, relocation.offset);
            }
            return image.base + addend;
        case lift::kRelocAbs64:
        case lift::kRelocGlobDat:
        case lift::kRelocJumpSlot:
            break;
        default:
            return Failf(Errc::kUnsupported, "relocation type {} at {}+{:#x}", relocation.type, image.name, relocation.offset);
    }

    if (relocation.symbol == 0) {
        return addend;
    }
    const auto& symbol = image.module.symbols[relocation.symbol];
    if (symbol.type == lift::kSymbolTls || symbol.type == lift::kSymbolIfunc) {
        return Failf(Errc::kUnsupported, "symbol '{}' requires TLS or a resolver at {}+{:#x}",
                     symbol.name, image.name, relocation.offset);
    }
    const bool preemptible = symbol.visibility == lift::kVisibilityDefault &&
        (symbol.binding == lift::kBindingGlobal || symbol.binding == lift::kBindingWeak);
    if (symbol.defined && !preemptible) {
        return DefinitionAddress(image, symbol).transform([addend](auto address) { return address + addend; });
    }
    if (!symbol.defined) {
        if (symbol.visibility != lift::kVisibilityDefault) {
            return Failf(Errc::kUnsupported, "undefined non-default symbol '{}' at {}+{:#x}",
                         symbol.name, image.name, relocation.offset);
        }
        if (const auto slot = imports.find(symbol.name); slot != imports.end()) {
            if (relocation.addend != 0 || (symbol.type != lift::kSymbolFunction && symbol.type != lift::kSymbolNoType)) {
                return Failf(Errc::kUnsupported, "import '{}' at {}+{:#x} cannot address a function thunk",
                             symbol.name, image.name, relocation.offset);
            }
            return slot->second;
        }
    }
    if (const auto binding = exports.find(symbol.name); binding != exports.end()) {
        const auto& definition = *binding->second.symbol;
        if ((symbol.type != lift::kSymbolNoType && definition.type != lift::kSymbolNoType &&
             symbol.type != definition.type) ||
            (relocation.type == lift::kRelocJumpSlot && definition.type == lift::kSymbolObject)) {
            return Failf(Errc::kUnsupported, "import '{}' at {}+{:#x} has an incompatible definition in {}",
                         symbol.name, image.name, relocation.offset, binding->second.image->name);
        }
        return DefinitionAddress(*binding->second.image, definition)
            .transform([addend](auto address) { return address + addend; });
    }
    if (symbol.defined) {
        return DefinitionAddress(image, symbol).transform([addend](auto address) { return address + addend; });
    }
    if (symbol.binding == lift::kBindingWeak) {
        return addend;
    }
    return Failf(Errc::kNotFound, "unresolved import '{}' at {}+{:#x}", symbol.name, image.name, relocation.offset);
}

Status ApplyRelocations(GuestMemory& memory, const LoadedImage& image,
                        const ImportSlots& imports, const Exports& exports) {
    std::set<std::uint64_t> places;
    for (const auto& relocation : image.module.relocations) {
        const auto next = places.lower_bound(relocation.offset);
        if ((next != places.end() && *next - relocation.offset < sizeof(std::uint64_t)) ||
            (next != places.begin() && relocation.offset - *std::prev(next) < sizeof(std::uint64_t))) {
            return Failf(Errc::kCorrupt, "overlapping relocation at {}+{:#x}", image.name, relocation.offset);
        }
        places.emplace_hint(next, relocation.offset);

        const auto value = RelocationValue(image, relocation, imports, exports);
        if (!value) {
            return std::unexpected(value.error());
        }
        if (!memory.Write(image.base + relocation.offset, std::as_bytes(std::span(&*value, 1)))) {
            return Failf(Errc::kCorrupt, "relocation target {}+{:#x} is outside writable memory",
                         image.name, relocation.offset);
        }
    }
    return {};
}

Result<LoadedImage> ReadImage(const BootModule& input) {
    if (!input.program || input.base % 4096 != 0) {
        return Failf(Errc::kInvalidArgument, "invalid descriptor or base for {}", input.name);
    }
    const auto& program = *input.program;
    Sha256Digest build_id;
    Sha256Digest digest;
    std::ranges::copy(program.build_id, build_id.begin());
    std::ranges::copy(program.sha256, digest.begin());
    auto nso = nx::ReadPinnedNso(input.path, build_id, digest, input.name);
    if (!nso) {
        return std::unexpected(nso.error());
    }
    auto module = lift::LoadModule(std::move(*nso));
    if (!module) {
        return Failf(module.error().code(), "{}: {}", input.name, module.error().message());
    }
    if (module->text.end != program.text_size ||
        (input.name == "main" && !nx::RangeFits(program.entry, 4, program.text_size))) {
        return Failf(Errc::kCorrupt, "compiled entry or text size differs from {}", input.name);
    }
    if (module->zero_fill.end > UINT64_MAX - input.base) {
        return Failf(Errc::kInvalidArgument, "invalid NSO guest base address for {}", input.name);
    }
    if (program.patch_count != 0 && !program.patches) {
        return Failf(Errc::kCorrupt, "missing code patches for {}", input.name);
    }
    auto patched = lift::ApplyCodePatches(*module, {program.patches, program.patch_count});
    if (!patched) {
        return std::unexpected(std::move(patched).error().WithContext(input.name));
    }
    return LoadedImage{input.name, input.base, input.program, std::move(*module), input.run_initializers};
}

std::uint64_t PageEnd(std::uint64_t offset) {
    return (offset + kPageSize - 1) & ~(kPageSize - 1);
}

Status PlaceImages(std::vector<LoadedImage>& images, std::uint64_t base) {
    std::vector<LoadedImage*> order;
    order.reserve(images.size());
    for (auto& image : images) {
        order.push_back(&image);
    }
    const auto rank = [](const LoadedImage* image) {
        return image->name == "rtld" ? 0 : image->name == "main" ? 1 : image->name == "sdk" ? 3 : 2;
    };
    std::ranges::stable_sort(order, {}, rank);
    for (auto* image : order) {
        image->base = base;
        const auto size = PageEnd(image->module.zero_fill.end);
        if (size > UINT64_MAX - base) {
            return Failf(Errc::kInvalidArgument, "packed NSO address overflows for {}", image->name);
        }
        base += size;
    }
    return {};
}

Status MapImage(GuestMemory& memory, const LoadedImage& image, bool packed) {
    const auto& module = image.module;
    const auto bytes = std::span<const std::byte>(module.image);
    std::uint64_t previous_end = 0;
    const auto map_segment = [&](lift::Range range, std::uint64_t mapped_end, GuestAccess access,
                                 GuestMemoryType type) -> Status {
        if (packed && previous_end < range.begin) {
            BIWA_RETURN_IF_ERROR(memory.Map(image.base + previous_end, range.begin - previous_end,
                                            GuestAccess::kNone, {}, GuestMemoryType::kReserved));
        }
        previous_end = mapped_end;
        if (range.begin == mapped_end) {
            return {};
        }
        return memory.Map(image.base + range.begin, mapped_end - range.begin, access,
                          bytes.subspan(range.begin, range.Size()), type);
    };
    const auto text_limit = module.rodata.Size() ? module.rodata.begin : module.data.begin;
    const auto text_end = packed ? std::min(PageEnd(module.text.end), text_limit) : module.text.end;
    BIWA_RETURN_IF_ERROR(map_segment(module.text, text_end, GuestAccess::kRead | GuestAccess::kExecute,
                                     GuestMemoryType::kCode));
    if (module.rodata.Size() != 0) {
        const auto ro_end = packed ? std::min(PageEnd(module.rodata.end), module.data.begin) : module.rodata.end;
        BIWA_RETURN_IF_ERROR(map_segment(module.rodata, ro_end, GuestAccess::kRead, GuestMemoryType::kCode));
    }
    const auto data_end = packed ? PageEnd(module.zero_fill.end) : module.zero_fill.end;
    return map_segment(module.data, data_end, kReadWrite, GuestMemoryType::kCodeData);
}

Status AppendInitializers(LoadedProcess& process, const LoadedImage& image) {
    if (!image.run_initializers) {
        return {};
    }
    if (image.module.init) {
        process.initializers.push_back(image.base + *image.module.init);
    }
    for (auto offset = image.module.init_array.begin; offset < image.module.init_array.end;
         offset += sizeof(std::uint64_t)) {
        std::uint64_t entry = 0;
        if (!process.memory.Read(image.base + offset, std::as_writable_bytes(std::span(&entry, 1)))) {
            return Failf(Errc::kCorrupt, "unreadable DT_INIT_ARRAY slot at {}+{:#x}", image.name, offset);
        }
        if (entry == 0) {
            continue;
        }
        if (entry % 4 != 0 || !process.memory.CanAccess(entry, 4, GuestAccess::kExecute)) {
            return Failf(Errc::kCorrupt, "DT_INIT_ARRAY slot at {}+{:#x} points outside executable code ({:#x})",
                         image.name, offset, entry);
        }
        process.initializers.push_back(entry);
    }
    return {};
}

Result<LoadedProcess> LoadImages(const std::filesystem::path& path, const BiwaNsoProgram& program,
                                 const BootOptions& options, std::uint64_t address_limit = 0) {
    LoadedProcess process{.memory = GuestMemory{address_limit}};
    if (options.fastmem) {
        BIWA_RETURN_IF_ERROR(process.memory.ReserveFastmem());
    }
    auto main = ReadImage({"main", path, options.base, &program, options.run_main_initializers});
    if (!main) {
        return std::unexpected(main.error());
    }
    if (!options.boot_rtld && !options.apply_main_relocations &&
        (options.run_main_initializers || !options.companions.empty() || !options.imports.empty() ||
         std::ranges::any_of(main->module.relocations, [](const auto& relocation) {
             return relocation.type != lift::kRelocRelative;
         }))) {
        return Fail(Errc::kInvalidArgument,
                    "guest relocation requires a standalone main with relative relocations and guest initialization");
    }
    std::vector<LoadedImage> images;
    images.reserve(options.companions.size() + 1);
    images.push_back(std::move(*main));
    const bool packed = options.contiguous_modules || options.boot_rtld;
    std::set<std::string_view> names{"main"};
    for (const auto& companion : options.companions) {
        if (companion.name.empty() || !names.insert(companion.name).second) {
            return Failf(Errc::kInvalidArgument, "invalid or duplicate module name '{}'", companion.name);
        }
        auto input = companion;
        if (packed) {
            input.base = 0;
        }
        auto image = ReadImage(input);
        if (!image) {
            return std::unexpected(image.error());
        }
        if (!packed) {
            const auto end = image->base + image->module.zero_fill.end;
            for (const auto& previous : images) {
                if (image->base < previous.base + previous.module.zero_fill.end && previous.base < end) {
                    return Failf(Errc::kInvalidArgument, "guest image ranges overlap for {} and {}", image->name, previous.name);
                }
            }
        }
        images.push_back(std::move(*image));
    }
    if (options.boot_rtld && (!names.contains("rtld") || options.identity.thread_handle == 0 || !options.imports.empty())) {
        return Fail(Errc::kInvalidArgument, "rtld boot requires an rtld NSO, a main thread handle, and guest-owned imports");
    }
    if (packed) {
        BIWA_RETURN_IF_ERROR(PlaceImages(images, options.base));
    }

    process.modules.reserve(images.size());
    auto& memory = process.memory;
    Exports exports;
    for (const auto& image : images) {
        BIWA_RETURN_IF_ERROR(MapImage(memory, image, packed));
        if (options.boot_rtld && image.name == "rtld") {
            process.entry_module = process.modules.size();
        }
        process.modules.push_back({image.program, image.base});
        if (!options.boot_rtld && !options.companions.empty()) {
            for (const auto& symbol : image.module.symbols) {
                if (IsExport(symbol)) {
                    const auto [binding, inserted] = exports.try_emplace(symbol.name, Export{&image, &symbol});
                    if (!inserted && symbol.binding == lift::kBindingGlobal &&
                        binding->second.symbol->binding == lift::kBindingWeak) {
                        binding->second = Export{&image, &symbol};
                    }
                }
            }
        }
    }
    const auto imports = ReserveThunks(memory, options);
    if (!imports) {
        return std::unexpected(imports.error());
    }
    if (!options.boot_rtld) {
        for (const auto& image : std::span(images).subspan(options.apply_main_relocations ? 0 : 1)) {
            BIWA_RETURN_IF_ERROR(ApplyRelocations(memory, image, *imports, exports));
        }
        for (auto image = images.rbegin(); image != images.rend(); ++image) {
            BIWA_RETURN_IF_ERROR(AppendInitializers(process, *image));
        }
    }
    if (options.diagnostic_output || options.trace_output) {
        process.trace_modules.reserve(images.size());
        for (auto& image : images) {
            process.trace_modules.push_back(MakeTraceModule(image.name, image.base, image.module));
        }
    }
    return process;
}

}  // namespace

Result<GuestMemory> LoadBootImage(const std::filesystem::path& path, const BiwaNsoProgram& program,
                                 std::uint64_t base) {
    return LoadImages(path, program, {.base = base, .run_main_initializers = false})
        .transform([](LoadedProcess&& process) { return std::move(process.memory); });
}

Result<BootReport> BootNso(const std::filesystem::path& path, const BiwaNsoProgram& program, BootOptions options) {
    if (options.romfs_storage && !options.romfs_image.empty()) {
        return Fail(Errc::kInvalidArgument, "configure one RomFS source for the guest process");
    }
    if (options.identity.thread_handle >= kCurrentThreadHandle) {
        return Fail(Errc::kInvalidArgument, "a bootstrap thread handle cannot use the pseudo-handle range");
    }
    if (options.stack_size == 0 || options.stack_size % kBootStackPageSize != 0 ||
        options.stack_size > kMaxBootStackSize) {
        return Fail(Errc::kInvalidArgument, "guest stack size must be page aligned and between 4 KiB and 64 MiB");
    }
    if (options.heap_base == 0 || options.heap_base % kHeapGranularity != 0 ||
        options.heap_capacity == 0 || options.heap_capacity % kHeapGranularity != 0 ||
        options.heap_capacity > kMaxHeapSize) {
        return Fail(Errc::kInvalidArgument, "guest heap configuration uses an invalid size or alignment");
    }
    if (options.system_resource_size % kPageSize != 0 || options.system_resource_size > kMaxSystemResourceSize) {
        return Fail(Errc::kInvalidArgument, "guest system resource size must be page aligned and at most 510 MiB");
    }
    std::array<char, 8> language_code{};
    if (options.settings_language_code.empty() || options.settings_language_code.size() >= language_code.size() ||
        options.settings_language_code.contains('\0')) {
        return Fail(Errc::kInvalidArgument, "settings language code must contain one to seven non-NUL bytes");
    }
    std::ranges::copy(options.settings_language_code, language_code.begin());
    auto fonts = ReadSharedFontOverrides(options.shared_fonts_directory);
    if (!fonts) {
        return std::unexpected(std::move(fonts).error().WithContext("loading shared fonts"));
    }
    auto process = LoadImages(path, program, options, kAddressSpaceSize);
    if (!process) {
        return std::unexpected(std::move(process).error());
    }
    BIWA_RETURN_IF_ERROR(process->memory.Map(kStackTop - options.stack_size, options.stack_size, kReadWrite, {},
                                             GuestMemoryType::kStack));
    constexpr auto main_tlr = kThreadLocalPage + kMainThreadLocalOffset;
    std::array<std::byte, kPageSize> tlr{};
    std::memcpy(tlr.data() + kMainThreadLocalOffset + kGuestTlrHandleOffset, &options.identity.thread_handle,
                sizeof(options.identity.thread_handle));
    BIWA_RETURN_IF_ERROR(process->memory.Map(kThreadLocalPage, tlr.size(), kReadWrite, tlr,
                                             GuestMemoryType::kThreadLocal));
    BIWA_RETURN_IF_ERROR(process->memory.ReserveHeap(options.heap_base, options.heap_capacity));
    if (options.system_resource_size != 0) {
        BIWA_RETURN_IF_ERROR(process->memory.ReserveAlias(kAliasRegionBase, kAliasRegionSize));
    }
    auto romfs = std::move(options.romfs_storage);
    if (!options.romfs_image.empty()) {
        auto input = nx::OpenFileStorage(options.romfs_image);
        if (!input) {
            return std::unexpected(std::move(input).error().WithContext("opening RomFS image"));
        }
        romfs = std::move(*input);
    }
    BootReport report;
    report.cpu.sp = kStackTop;
    report.cpu.x[1] = options.identity.thread_handle;
    report.cpu.tpidrro_el0 = main_tlr;
    if (!options.cooperative_threads) {
        process->memory.EnableConcurrency();
    }
    Execution execution{
        .memory = process->memory, .options = options,
        .total_memory = process->memory.AccessibleBytes() + options.heap_capacity,
        .ipc = Ipc(options.identity.thread_handle, language_code, std::move(romfs), options.identity.process_id,
                   std::move(*fonts), options.identity.program_id, options.save_directory, options.ephemeral_save),
        .trace = GuestTrace(options, process->memory, process->trace_modules),
        .control = {.remaining = options.max_blocks, .limited = options.max_blocks != 0},
        .coverage = {},
        .threads = GuestThreads(process->memory, report.cpu, options, execution.control, execution.ipc),
    };
    // Closing the window also wakes guest threads blocked on Horizon waits.
    // Unregister before destroying execution. Never terminate a host thread
    // during a filesystem operation or commit uncommitted save data on exit.
    std::stop_callback close(options.window_close, [&execution] { execution.threads.Stop(); });
    constexpr auto return_pc = UINT64_MAX - 3;
    execution.threads.SetRunner([&](BiwaCpu& cpu) {
        FaultHistory::Scope worker_history(execution.history.get());
        DispatchState state{execution, &cpu};
        auto context = MakeContext(state, process->modules.front().base);
        try {
            const auto result = biwa_nso_resume(process->modules.data(), process->modules.size(), &cpu, &context, return_pc);
            const std::lock_guard lock(execution.state_mutex);
            execution.interpreted += state.interpreted;
            if (result != BIWA_NSO_OK && result != BIWA_NSO_THREAD_EXIT && !biwa_nso_stopped(&execution.control)) {
                if (execution.history && result == BIWA_NSO_MEMORY_FAULT) {
                    execution.threads.DumpStates();
                    execution.history->Dump(cpu);
                }
                execution.worker_stop.emplace(cpu, result, context.fault_address, context.svc, state.diagnosed);
                execution.threads.Stop();
            }
        } catch (...) {
            const std::lock_guard lock(execution.state_mutex);
            if (!biwa_nso_stopped(&execution.control)) {
                execution.worker_error = std::current_exception();
                execution.threads.Stop();
            }
        }
    });
    FaultHistory::Scope main_history(execution.history.get());
    DispatchState state{execution, options.cooperative_threads ? nullptr : &report.cpu};
    auto context = MakeContext(state, process->modules.front().base);
    BiwaNsoStartup startup{.initializers = process->initializers.data(), .count = process->initializers.size(),
                           .entry_module = process->entry_module};
    report.result = biwa_nso_execute_startup(process->modules.data(), process->modules.size(), &report.cpu, &context,
                                            return_pc, options.cooperative_threads ? options.max_blocks : 0, &startup);
    if (execution.history && report.result == BIWA_NSO_MEMORY_FAULT) {
        execution.threads.DumpStates();
        execution.history->Dump(report.cpu);
    }
    if (report.result == BIWA_NSO_THREAD_EXIT) {
        execution.threads.WaitAfterMainExit();
    }
    {
        const std::lock_guard lock(execution.state_mutex);
        execution.threads.Stop();
    }
    execution.threads.JoinWorkers();
    if (execution.history && !execution.worker_stop && std::getenv("BIWA_HISTORY_SUCCESS"))
        execution.history->Dump(report.cpu);
    if (execution.worker_error) {
        std::rethrow_exception(execution.worker_error);
    }
    report.initializers_scheduled = startup.count;
    report.initializers_completed = startup.completed;
    report.fault_address = context.fault_address;
    report.svc = context.svc;
    bool diagnosed = state.diagnosed;
    if (const auto& stopped = execution.worker_stop) {
        report.cpu = stopped->cpu;
        report.result = stopped->result;
        report.fault_address = stopped->fault_address;
        report.svc = stopped->svc;
        diagnosed = stopped->diagnosed;
    }
    if (options.window_close.stop_requested() && (report.result == BIWA_NSO_BLOCK_LIMIT ||
        report.result == BIWA_NSO_THREAD_EXIT || report.result == BIWA_NSO_OK)) {
        report.result = BIWA_NSO_WINDOW_CLOSED;
    }
    if (!diagnosed && report.result != BIWA_NSO_OK && report.result != BIWA_NSO_THREAD_EXIT &&
        report.result != BIWA_NSO_WINDOW_CLOSED) {
        execution.trace.Stop(report.cpu, report.result, report.fault_address);
    }
    report.interpreted_instructions = execution.interpreted + state.interpreted;
    if (options.fallback_profile) {
        *options.fallback_profile << "# interpreted " << report.interpreted_instructions << " stride 4093\n";
        for (const auto& [key, hits] : execution.samples) {
            const auto module = std::ranges::find(process->modules, key.first, &BiwaNsoLoadedModule::base);
            if (module == process->modules.end()) continue;
            const auto index = module - process->modules.begin();
            const auto name = index ? options.companions[index - 1].name : std::string_view("main");
            *options.fallback_profile << std::format("{} {:#x} {}\n", name, key.second, hits);
        }
    }
    if (const auto main = execution.coverage.find(process->modules.front().base); main != execution.coverage.end()) {
        report.coverage.assign(main->second.begin(), main->second.end());
    }
    for (std::size_t i = 0; i < options.companions.size(); ++i) {
        if (const auto covered = execution.coverage.find(process->modules[i + 1].base); covered != execution.coverage.end()) {
            report.companion_coverage.emplace(options.companions[i].name,
                std::vector<std::uint64_t>(covered->second.begin(), covered->second.end()));
        }
    }
    return report;
}

}  // namespace biwa::runtime
