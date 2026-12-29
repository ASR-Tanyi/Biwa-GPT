// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "biwa/lift/module.h"
#include "biwa/runtime/boot.h"

namespace biwa::runtime {

struct IpcCall;

struct TraceModule {
    std::string_view name;
    std::uint64_t base;
    lift::Range text;
    std::vector<lift::Symbol> symbols;
};

TraceModule MakeTraceModule(std::string_view name, std::uint64_t base, lift::Module& module);

class GuestTrace {
   public:
    GuestTrace(const BootOptions& options, const GuestMemory& memory, std::span<const TraceModule> modules);

    [[nodiscard]] bool enabled() const { return output_ || diagnostics_; }
    [[nodiscard]] bool recording() const { return output_ != nullptr; }
    std::mutex& DebugMutex() { return diagnostics_mutex_; }

    std::string WaitSites(const BiwaCpu& cpu) const;
    void EnterModule(const BiwaCpu& cpu);
    void Svc(const BiwaCpu& cpu, std::uint16_t number, const std::array<std::uint64_t, 6>& arguments,
             std::optional<BiwaNsoResult> result);
    void Ipc(const BiwaCpu& cpu, std::uint16_t number, std::uint32_t handle, const IpcCall& call,
             std::uint32_t transport, std::string_view issue);
    void Nvn(const BiwaCpu& cpu, const BiwaNsoContext& context, std::string_view procedure, const char* reason, bool lookup);
    void Stop(const BiwaCpu& cpu, BiwaNsoResult result, std::uint64_t fault_address);

   private:
    struct Location {
        std::uint64_t pc;
        std::string_view module{};
        std::uint64_t offset = 0;
        std::string_view symbol{};
        std::uint64_t symbol_offset = 0;

        [[nodiscard]] std::string Format() const;
        [[nodiscard]] nlohmann::json Json() const;
    };

    [[nodiscard]] const TraceModule* ModuleAt(std::uint64_t pc) const;
    [[nodiscard]] Location Locate(std::uint64_t pc) const;
    [[nodiscard]] std::vector<Location> Backtrace(const BiwaCpu& cpu, const Location& site) const;
    [[nodiscard]] std::uint32_t ThreadHandle(const BiwaCpu& cpu) const;
    void Record(const BiwaCpu& cpu, std::uint64_t pc, nlohmann::json event, std::string_view diagnostic,
                bool print_diagnostic = true);

    std::ostream* const output_;
    std::ostream* const diagnostics_;
    const GuestMemory& memory_;
    const std::span<const TraceModule> modules_;
    std::mutex trace_mutex_;
    std::mutex diagnostics_mutex_;
    std::vector<bool> entered_;
};

}  // namespace biwa::runtime
