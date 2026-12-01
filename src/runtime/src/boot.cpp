// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/boot.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <utility>

#include "biwa/a64/decoder.h"
#include "biwa/a64/interpreter.h"
#include "biwa/a64/lowering.h"
#include "biwa/lift/module.h"

namespace biwa::runtime {
namespace {

using a64::Op;

constexpr std::uint64_t kStackBase = UINT64_C(0x7fff000000);
constexpr std::uint64_t kStackSize = 64 * 1024;
constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;

struct Execution {
    GuestMemory& memory;
    std::set<std::uint64_t> coverage;
    std::size_t interpreted = 0;
};

bool ReadGuest(void* state, std::uint64_t address, void* out, std::size_t size) {
    return static_cast<Execution*>(state)->memory.Read(address, {static_cast<std::byte*>(out), size});
}

bool WriteGuest(void* state, std::uint64_t address, const void* data, std::size_t size) {
    return static_cast<Execution*>(state)->memory.Write(address, {static_cast<const std::byte*>(data), size});
}

bool ProbeGuest(void* state, std::uint64_t address, std::size_t size, bool writable) {
    const auto access = writable ? GuestAccess::kWrite : GuestAccess::kRead;
    return static_cast<Execution*>(state)->memory.CanAccess(address, size, access);
}

bool ReadExclusive(void* state, std::uint64_t address, void* out, std::size_t size) {
    return static_cast<Execution*>(state)->memory.ReadExclusive(address, {static_cast<std::byte*>(out), size});
}

bool WriteExclusive(void* state, std::uint64_t address, const void* data, std::size_t size, bool* stored) {
    return static_cast<Execution*>(state)->memory.WriteExclusive(
        address, {static_cast<const std::byte*>(data), size}, *stored);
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

BiwaNsoResult StepChecked(BiwaCpu& cpu, BiwaNsoContext& context, std::uint32_t word) {
    const auto op = a64::Decode(word);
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
        const auto result = biwa_nso_load_store(&cpu, &context, word);
        if (result == BIWA_NSO_OK) {
            cpu.pc += 4;
        }
        return result;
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
    auto& execution = *static_cast<Execution*>(context->state);
    const auto pc = cpu->pc;
    std::uint32_t word = 0;
    if (!execution.memory.Fetch(pc, word)) {
        context->fault_address = pc;
        return BIWA_NSO_MEMORY_FAULT;
    }
    const auto result = StepChecked(*cpu, *context, word);
    if (result == BIWA_NSO_OK || result == BIWA_NSO_SUPERVISOR_CALL) {
        ++execution.interpreted;
        if (new_entry) {
            execution.coverage.insert(pc - context->base);
        }
    }
    return result;
}

using ImportSlots = std::map<std::string_view, std::uint64_t>;

Result<ImportSlots> ReserveThunks(GuestMemory& memory, const BootOptions& options) {
    if (!options.thunks.empty()) {
        if (options.thunk_base == 0 || options.thunk_base % 4 != 0 ||
            options.thunks.size() > (UINT64_MAX - options.thunk_base) / 4) {
            return Fail(Errc::kInvalidArgument, "invalid guest thunk range");
        }
        BIWA_RETURN_IF_ERROR(memory.Map(options.thunk_base, options.thunks.size() * 4, GuestAccess::kNone));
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

Result<std::uint64_t> RelocationValue(const lift::Module& module, const lift::Relocation& relocation,
                                      std::uint64_t base, const ImportSlots& imports) {
    const auto addend = static_cast<std::uint64_t>(relocation.addend);
    switch (relocation.type) {
        case lift::kRelocRelative:
            if (relocation.symbol != 0) {
                return Fail(Errc::kCorrupt, "invalid relative relocation symbol");
            }
            if ((relocation.addend < 0 && (UINT64_C(0) - addend) > base) ||
                (relocation.addend >= 0 && addend > UINT64_MAX - base)) {
                return Failf(Errc::kCorrupt, "relative relocation overflows at main+{:#x}", relocation.offset);
            }
            return base + addend;
        case lift::kRelocAbs64:
        case lift::kRelocGlobDat:
        case lift::kRelocJumpSlot:
            break;
        default:
            return Failf(Errc::kUnsupported, "relocation type {} at main+{:#x}", relocation.type, relocation.offset);
    }

    if (relocation.symbol == 0) {
        return addend;
    }
    const auto& symbol = module.symbols[relocation.symbol];
    if (symbol.type == lift::kSymbolTls || symbol.type == lift::kSymbolIfunc) {
        return Failf(Errc::kUnsupported, "symbol '{}' requires TLS or a resolver at main+{:#x}",
                     symbol.name, relocation.offset);
    }
    if (symbol.defined) {
        if (symbol.section == lift::kAbsoluteSection) {
            return symbol.value + addend;
        }
        if (symbol.section >= lift::kFirstSpecialSection || symbol.value > module.zero_fill.end) {
            return Failf(Errc::kUnsupported, "invalid definition for '{}' at main+{:#x}", symbol.name, relocation.offset);
        }
        return base + symbol.value + addend;
    }
    if (const auto slot = imports.find(symbol.name); slot != imports.end()) {
        if (relocation.addend != 0 || (symbol.type != lift::kSymbolFunction && symbol.type != lift::kSymbolNoType)) {
            return Failf(Errc::kUnsupported, "import '{}' at main+{:#x} cannot address a function thunk",
                         symbol.name, relocation.offset);
        }
        return slot->second;
    }
    if (symbol.binding == lift::kBindingWeak) {
        return addend;
    }
    return Failf(Errc::kNotFound, "unresolved import '{}' at main+{:#x}", symbol.name, relocation.offset);
}

Status ApplyRelocations(GuestMemory& memory, const lift::Module& module, std::uint64_t base,
                        const ImportSlots& imports) {
    std::set<std::uint64_t> places;
    for (const auto& relocation : module.relocations) {
        const auto next = places.lower_bound(relocation.offset);
        if ((next != places.end() && *next - relocation.offset < sizeof(std::uint64_t)) ||
            (next != places.begin() && relocation.offset - *std::prev(next) < sizeof(std::uint64_t))) {
            return Failf(Errc::kCorrupt, "overlapping relocation at main+{:#x}", relocation.offset);
        }
        places.emplace_hint(next, relocation.offset);

        const auto value = RelocationValue(module, relocation, base, imports);
        if (!value) {
            return std::unexpected(value.error());
        }
        if (!memory.Write(base + relocation.offset, std::as_bytes(std::span(&*value, 1)))) {
            return Failf(Errc::kCorrupt, "relocation target main+{:#x} is outside writable memory", relocation.offset);
        }
    }
    return {};
}

Result<GuestMemory> LoadImage(const std::filesystem::path& path, const BiwaNsoProgram& program,
                              const BootOptions& options) {
    const auto base = options.base;
    Sha256Digest build_id;
    Sha256Digest digest;
    std::ranges::copy(program.build_id, build_id.begin());
    std::ranges::copy(program.sha256, digest.begin());
    auto nso = nx::ReadPinnedNso(path, build_id, digest);
    if (!nso) {
        return std::unexpected(std::move(nso).error());
    }
    auto module = lift::LoadModule(std::move(*nso));
    if (!module) {
        return std::unexpected(std::move(module).error());
    }
    if (module->text.end != program.text_size || !nx::RangeFits(program.entry, 4, program.text_size)) {
        return Fail(Errc::kCorrupt, "compiled entry or text size differs from the loaded module");
    }
    if (base % 4096 != 0 || module->zero_fill.end > UINT64_MAX - base) {
        return Fail(Errc::kInvalidArgument, "invalid NSO guest base address");
    }

    GuestMemory memory;
    const auto image = std::span<const std::byte>(module->image);
    const auto map_segment = [&](lift::Range range, GuestAccess access) -> Status {
        if (range.Size() == 0) {
            return {};
        }
        return memory.Map(base + range.begin, range.Size(), access, image.subspan(range.begin, range.Size()));
    };
    BIWA_RETURN_IF_ERROR(map_segment(module->text, GuestAccess::kRead | GuestAccess::kExecute));
    BIWA_RETURN_IF_ERROR(map_segment(module->rodata, GuestAccess::kRead));
    const auto data_size = module->zero_fill.end - module->data.begin;
    if (data_size != 0) {
        BIWA_RETURN_IF_ERROR(memory.Map(base + module->data.begin, data_size, kReadWrite,
                                        image.subspan(module->data.begin, module->data.Size())));
    }
    const auto imports = ReserveThunks(memory, options);
    if (!imports) {
        return std::unexpected(imports.error());
    }
    BIWA_RETURN_IF_ERROR(ApplyRelocations(memory, *module, base, *imports));
    return memory;
}

}  // namespace

Result<GuestMemory> LoadBootImage(const std::filesystem::path& path, const BiwaNsoProgram& program,
                                 std::uint64_t base) {
    return LoadImage(path, program, {.base = base});
}

Result<BootReport> BootNso(const std::filesystem::path& path, const BiwaNsoProgram& program, BootOptions options) {
    auto memory = LoadImage(path, program, options);
    if (!memory) {
        return std::unexpected(std::move(memory).error());
    }
    BIWA_RETURN_IF_ERROR(memory->Map(kStackBase, kStackSize, kReadWrite));
    BootReport report;
    report.cpu.sp = kStackBase + kStackSize;
    Execution execution{.memory = *memory, .coverage = {}};
    BiwaNsoContext context{
        .base = options.base, .state = &execution, .read = ReadGuest, .write = WriteGuest, .fallback = Fallback,
        .fault_address = 0, .svc = 0, .port_data = options.port_data,
        .thunk_base = options.thunk_base, .thunks = options.thunks.data(), .thunk_count = options.thunks.size(),
        .probe = ProbeGuest, .read_exclusive = ReadExclusive, .write_exclusive = WriteExclusive,
    };
    report.result = biwa_nso_execute(&program, &report.cpu, &context, UINT64_MAX - 3, options.max_blocks);
    report.fault_address = context.fault_address;
    report.svc = context.svc;
    report.interpreted_instructions = execution.interpreted;
    report.coverage.assign(execution.coverage.begin(), execution.coverage.end());
    return report;
}

}  // namespace biwa::runtime
