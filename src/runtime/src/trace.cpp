// SPDX-License-Identifier: GPL-3.0-or-later

#include "trace.h"

#include <algorithm>
#include <format>
#include <ostream>

#include <nlohmann/json.hpp>

#include "horizon_result.h"
#include "ipc.h"

namespace biwa::runtime {
namespace {

using Json = nlohmann::json;
constexpr std::size_t kMaxFrames = 32;
constexpr std::size_t kInstructionSize = 4;

std::string Hex(std::uint64_t value) { return std::format("{:#x}", value); }

std::uint64_t CallSite(std::uint64_t return_pc) {
    return return_pc >= kInstructionSize ? return_pc - kInstructionSize : return_pc;
}

std::string_view SvcName(std::uint16_t number) {
    constexpr std::string_view names[]{
        "", "SetHeapSize", "SetMemoryPermission", "SetMemoryAttribute", "MapMemory", "UnmapMemory",
        "QueryMemory", "ExitProcess", "CreateThread", "StartThread", "ExitThread", "SleepThread",
        "GetThreadPriority", "SetThreadPriority", "GetThreadCoreMask", "SetThreadCoreMask",
        "GetCurrentProcessorNumber", "SignalEvent", "ClearEvent", "MapSharedMemory", "UnmapSharedMemory",
        "CreateTransferMemory", "CloseHandle", "ResetSignal", "WaitSynchronization", "CancelSynchronization",
        "ArbitrateLock", "ArbitrateUnlock", "WaitProcessWideKeyAtomic", "SignalProcessWideKey", "GetSystemTick",
        "ConnectToNamedPort", "SendSyncRequestLight", "SendSyncRequest", "SendSyncRequestWithUserBuffer",
        "SendAsyncRequestWithUserBuffer", "GetProcessId", "GetThreadId", "Break", "OutputDebugString",
        "ReturnFromException", "GetInfo",
    };
    if (number < std::size(names)) {
        return names[number];
    }
    switch (number) {
        case 0x2c:
            return "MapPhysicalMemory";
        case 0x2d:
            return "UnmapPhysicalMemory";
        case 0x34:
            return "WaitForAddress";
        case 0x35:
            return "SignalToAddress";
        default:
            return {};
    }
}

std::string_view StopName(BiwaNsoResult result) {
    switch (result) {
        case BIWA_NSO_INVALID_PROGRAM:
            return "invalid guest program";
        case BIWA_NSO_MISSING_BLOCK:
            return "guest target has no executable block";
        case BIWA_NSO_BLOCK_LIMIT:
            return "guest block budget exhausted";
        case BIWA_NSO_MEMORY_FAULT:
            return "guest memory fault";
        case BIWA_NSO_UNSUPPORTED_INSTRUCTION:
            return "unsupported guest instruction";
        case BIWA_NSO_HOST_CALLBACK_FAILED:
            return "guest callback failed";
        case BIWA_NSO_NO_RUNNABLE_THREAD:
            return "no runnable guest thread";
        default:
            return "guest execution stopped";
    }
}

}  // namespace

TraceModule MakeTraceModule(std::string_view name, std::uint64_t base, lift::Module& module) {
    auto symbols = std::move(module.symbols);
    std::erase_if(symbols, [&](const lift::Symbol& symbol) {
        return !symbol.defined || symbol.section >= lift::kFirstSpecialSection || symbol.name.empty() ||
               !module.text.Contains(symbol.value) ||
               (symbol.type != lift::kSymbolFunction && symbol.type != lift::kSymbolNoType);
    });
    for (auto& symbol : symbols) {
        if (symbol.size == 0) {
            const auto fde = std::ranges::lower_bound(module.fdes, symbol.value, {}, &lift::Fde::begin);
            symbol.size = fde != module.fdes.end() && fde->begin == symbol.value ? fde->size : 1;
        }
    }
    std::ranges::sort(symbols, {}, &lift::Symbol::value);
    return {name, base, module.text, std::move(symbols)};
}

GuestTrace::GuestTrace(const BootOptions& options, const GuestMemory& memory, std::span<const TraceModule> modules)
    : output_(options.trace_output), diagnostics_(options.diagnostic_output), memory_(memory), modules_(modules),
      entered_(output_ ? modules.size() : 0) {}

const TraceModule* GuestTrace::ModuleAt(std::uint64_t pc) const {
    const auto found = std::ranges::find_if(modules_, [pc](const TraceModule& module) {
        return pc >= module.base && module.text.Contains(pc - module.base);
    });
    return found == modules_.end() ? nullptr : &*found;
}

GuestTrace::Location GuestTrace::Locate(std::uint64_t pc) const {
    Location location{.pc = pc};
    if (const auto* module = ModuleAt(pc)) {
        location.module = module->name;
        location.offset = pc - module->base;
        auto symbol = std::ranges::upper_bound(module->symbols, location.offset, {}, &lift::Symbol::value);
        while (symbol != module->symbols.begin()) {
            --symbol;
            if (const auto inside = location.offset - symbol->value; inside < symbol->size) {
                location.symbol = symbol->name;
                location.symbol_offset = inside;
                break;
            }
        }
    }
    return location;
}

std::string GuestTrace::Location::Format() const {
    if (module.empty()) {
        return Hex(pc);
    }
    auto text = std::format("{}+{:#x}", module, offset);
    if (!symbol.empty()) {
        text += std::format(" ({}+{:#x})", symbol, symbol_offset);
    }
    return text;
}

Json GuestTrace::Location::Json() const {
    nlohmann::json fields{{"pc", Hex(pc)}};
    if (!module.empty()) {
        fields["module"] = module;
        fields["offset"] = Hex(offset);
    }
    if (!symbol.empty()) {
        fields["symbol"] = symbol;
        fields["symbol_offset"] = Hex(symbol_offset);
    }
    return fields;
}

std::vector<GuestTrace::Location> GuestTrace::Backtrace(const BiwaCpu& cpu, const Location& site) const {
    std::vector frames{site};
    const auto append = [&](std::uint64_t return_pc) {
        const auto pc = CallSite(return_pc);
        if (frames.size() < kMaxFrames && return_pc >= kInstructionSize && pc % kInstructionSize == 0 &&
            pc != frames.back().pc && ModuleAt(pc)) {
            frames.push_back(Locate(pc));
        }
    };
    append(cpu.x[30]);
    const auto stack = memory_.Query(cpu.sp);
    auto frame = cpu.x[29];
    for (std::size_t walked = 0; frame != 0 && walked < kMaxFrames && frames.size() < kMaxFrames; ++walked) {
        std::array<std::uint64_t, 2> record;  // saved X29 and X30
        if (frame < cpu.sp || frame % alignof(std::uint64_t) || frame - stack.address >= stack.size ||
            sizeof(record) > stack.size - (frame - stack.address) ||
            !memory_.Read(frame, std::as_writable_bytes(std::span(record)))) {
            break;
        }
        append(record[1]);
        if (record[0] <= frame) {
            break;
        }
        frame = record[0];
    }
    return frames;
}

std::string GuestTrace::WaitSites(const BiwaCpu& cpu) const {
    std::string result;
    for (const auto& site : Backtrace(cpu, Locate(cpu.pc))) result += " " + site.Format();
    return result;
}

std::uint32_t GuestTrace::ThreadHandle(const BiwaCpu& cpu) const {
    std::uint32_t handle = 0;
    if (cpu.tpidrro_el0 <= UINT64_MAX - kGuestTlrHandleOffset) {
        (void)memory_.Read(cpu.tpidrro_el0 + kGuestTlrHandleOffset, std::as_writable_bytes(std::span(&handle, 1)));
    }
    return handle;
}

void GuestTrace::Record(const BiwaCpu& cpu, std::uint64_t pc, Json event, std::string_view diagnostic,
                        bool print_diagnostic) {
    const auto site = Locate(pc);
    const auto thread = ThreadHandle(cpu);
    const auto frames = diagnostic.empty() ? std::vector<Location>{} : Backtrace(cpu, site);
    if (output_) {
        event["thread_handle"] = Hex(thread);
        event["site"] = site.Json();
        if (!frames.empty()) {
            auto& stack = event["backtrace"] = Json::array();
            for (const auto& frame : frames) {
                stack.push_back(frame.Json());
            }
        }
        const std::lock_guard lock(trace_mutex_);
        *output_ << event.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n';
        output_->flush();
    }
    if (diagnostics_ && print_diagnostic && !diagnostic.empty()) {
        auto message = std::format("Biwa at {} (thread {:#x}): {}\n", site.Format(), thread, diagnostic);
        message += "Guest backtrace\n";
        for (std::size_t i = 0; i < frames.size(); ++i) {
            message += std::format("  #{} {}\n", i, frames[i].Format());
        }
        const std::lock_guard lock(diagnostics_mutex_);
        *diagnostics_ << message << std::flush;
    }
}

void GuestTrace::EnterModule(const BiwaCpu& cpu) {
    const auto* module = ModuleAt(cpu.pc);
    if (!module || !output_) {
        return;
    }
    {
        const std::lock_guard lock(trace_mutex_);
        const auto index = static_cast<std::size_t>(module - modules_.data());
        if (entered_[index]) {
            return;
        }
        entered_[index] = true;
    }
    Record(cpu, cpu.pc, {{"event", "module_entry"}, {"base", Hex(module->base)}}, {});
}

void GuestTrace::Svc(const BiwaCpu& cpu, std::uint16_t number, const std::array<std::uint64_t, 6>& arguments,
                     std::optional<BiwaNsoResult> result) {
    const auto name = SvcName(number);
    const bool guest_break = result == BIWA_NSO_SUPERVISOR_CALL && number == kSvcBreak;
    const bool unimplemented = result == BIWA_NSO_SUPERVISOR_CALL && number != kSvcExitProcess && !guest_break;
    const bool unknown_info = number == 0x29 && result == BIWA_NSO_OK && cpu.x[0] == KernelResult(120);
    if (!output_ && (!diagnostics_ || (!unimplemented && !unknown_info && !guest_break))) {
        return;
    }
    Json event{{"event", result ? "svc" : "svc_enter"}, {"svc", number}};
    if (result) {
        event["dispatch_result"] = static_cast<int>(*result);
    }
    if (!name.empty()) {
        event["name"] = name;
    }
    const auto operation = name.empty() ? std::format("SVC {:#x}", number) : std::format("SVC {:#x} ({})", number, name);
    std::string diagnostic;
    if (unimplemented) {
        event["issue"] = "unimplemented_svc";
        diagnostic = "unimplemented " + operation;
    }
    if (unknown_info) {
        event["issue"] = "unimplemented_info_type";
        const auto info_type = static_cast<std::uint32_t>(arguments[1]);
        event["info_type"] = info_type;
        diagnostic = std::format("unimplemented {} type {:#x}", operation, info_type);
    }
    if (guest_break) {
        const auto reason = static_cast<std::uint32_t>(arguments[0]);
        event["issue"] = "guest_break";
        event["reason"] = reason;
        diagnostic = std::format("{} reason {:#x}", operation, reason);
        std::uint32_t code;
        if (arguments[2] == sizeof(code) &&
            memory_.Read(arguments[1], std::as_writable_bytes(std::span(&code, 1)))) {
            event["guest_result"] = Hex(code);
            diagnostic += std::format(", guest result {:#x}", code);
        }
    }
    if (output_) {
        auto& args = event["args"] = Json::array();
        for (auto argument : arguments) {
            args.push_back(Hex(argument));
        }
        if (result == BIWA_NSO_OK) {
            event["x0"] = Hex(cpu.x[0]);
            event["x1"] = Hex(cpu.x[1]);
        }
    }
    Record(cpu, CallSite(cpu.pc), std::move(event), diagnostic);
}

void GuestTrace::Ipc(const BiwaCpu& cpu, std::uint16_t number, std::uint32_t handle, const IpcCall& call,
                     std::uint32_t transport, std::string_view issue) {
    if (!output_ && (!diagnostics_ || issue.empty())) {
        return;
    }
    Json event{{"event", "ipc"}, {"svc", number}, {"handle", Hex(handle)}, {"transport_result", Hex(transport)}};
    std::string target = call.service.empty() ? std::format("session {:#x}", handle) : std::string(call.service);
    if (!call.service.empty()) {
        event["service"] = call.service;
    }
    if (!call.protocol.empty()) {
        event["protocol"] = call.protocol;
        event["message"] = call.message;
    }
    if (call.tag) {
        event["hipc_tag"] = *call.tag;
    }
    if (call.command) {
        event["command"] = *call.command;
        target += std::format(" {} {:#x} ({})", call.control ? "control" : "command", *call.command, *call.command);
    } else if (call.tag) {
        target += std::format(" HIPC type {:#x}", *call.tag);
    }
    if (call.domain_object) {
        event["domain_object"] = *call.domain_object;
        target += std::format(" domain object {:#x}", *call.domain_object);
    }
    if (call.binder_transaction) {
        event["binder_transaction"] = *call.binder_transaction;
        target += std::format(" Binder transaction {:#x}", *call.binder_transaction);
    }
    if (call.requested_service.front() != '\0') {
        const std::string_view name(call.requested_service.begin(), std::ranges::find(call.requested_service, '\0'));
        event["requested_service"] = name;
        target += " for " + Json(name).dump(-1, ' ', true, Json::error_handler_t::replace);
    }
    if (call.result) {
        event["service_result"] = Hex(*call.result);
    }
    if (call.romfs_read) {
        event["romfs_read"] = {{"offset", Hex((*call.romfs_read)[0])}, {"size", (*call.romfs_read)[1]}};
    }
    if (!call.romfs_error.empty()) {
        event["detail"] = call.romfs_error;
    }
    if (!issue.empty()) {
        event["issue"] = issue;
    }
    auto diagnostic = issue.empty() ? std::string{} :
        std::format("IPC {} [{}, {:#x}]", target, issue, transport ? transport : call.result.value_or(0));
    if (issue == "missing_romfs") {
        diagnostic += " requires the matching RomFS image via --romfs or the prepared workspace";
    }
    if (!call.romfs_error.empty()) {
        diagnostic += ": " + call.romfs_error;
    }
    Record(cpu, CallSite(cpu.pc), std::move(event), diagnostic);
}

void GuestTrace::Nvn(const BiwaCpu& cpu, const BiwaNsoContext& context, std::string_view procedure, const char* reason,
                     bool lookup) {
    if (!output_ && (!diagnostics_ || !reason)) {
        return;
    }
    const auto pc = cpu.pc;
    const bool thunk = pc >= context.thunk_base && (pc - context.thunk_base) / 4 < context.thunk_count;
    Json event{{"event", "nvn"}, {"procedure", procedure}, {"operation", lookup ? "lookup" : "call"}};
    if (thunk) {
        event["slot"] = (pc - context.thunk_base) / 4;
    }
    if (reason) {
        event["issue"] = lookup ? "unknown_procedure" : "call_failed";
        event["detail"] = reason;
    }
    const auto lr = CallSite(cpu.x[30]);
    const auto site = ModuleAt(lr) ? lr : pc;
    // NVN loaders probe many optional names at startup. Keep those results in the trace and reserve
    // backtraces on stderr for calls that fail.
    const auto diagnostic = reason ?
        std::format("NVN {} ({})", Json(procedure).dump(-1, ' ', true, Json::error_handler_t::replace), reason) : std::string{};
    Record(cpu, site, std::move(event), diagnostic, !lookup || !output_);
}

void GuestTrace::Stop(const BiwaCpu& cpu, BiwaNsoResult result, std::uint64_t fault_address) {
    if (!enabled()) {
        return;
    }
    Json event{{"event", "stop"}, {"dispatch_result", static_cast<int>(result)}};
    std::string diagnostic(StopName(result));
    if (result == BIWA_NSO_MEMORY_FAULT) {
        event["fault_address"] = Hex(fault_address);
        diagnostic += std::format(" at address {:#x}", fault_address);
    }
    if (result == BIWA_NSO_UNSUPPORTED_INSTRUCTION) {
        std::uint32_t instruction = 0;
        if (memory_.Fetch(cpu.pc, instruction)) {
            event["instruction"] = Hex(instruction);
            diagnostic += std::format(" {:#010x}", instruction);
        }
    }
    Record(cpu, cpu.pc, std::move(event), diagnostic);
}

}  // namespace biwa::runtime
