// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/boot.h"

#include <algorithm>
#include <iterator>
#include <set>
#include <span>
#include <utility>

#include "biwa/a64/decoder.h"
#include "biwa/a64/interpreter.h"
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

bool IsRegisterStep(Op op) {
    switch (op) {
        case Op::ADR:
        case Op::ADRP:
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
        case Op::NOP:
            return true;
        default:
            return a64::IsImmediateIntegerOp(op);
    }
}

BiwaNsoResult StepChecked(BiwaCpu& cpu, BiwaNsoContext& context, std::uint32_t word) {
    if (biwa_nso_is_load_store(word)) {
        const auto result = biwa_nso_load_store(&cpu, &context, word);
        if (result == BIWA_NSO_OK) {
            cpu.pc += 4;
        }
        return result;
    }
    const auto op = a64::Decode(word);
    if (op == Op::SVC) {
        return biwa_nso_svc(&cpu, &context, static_cast<std::uint16_t>(a64::Field(*op, word, 'i')));
    }
    // The original interpreter has identity-mapped memory paths. Use it only for register forms.
    if (!op || (!IsRegisterStep(*op) && word != 0xd503201f) || a64::Step(cpu, word) != a64::StepResult::kOk) {
        return BIWA_NSO_UNSUPPORTED_INSTRUCTION;
    }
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

Status ApplyRelocations(GuestMemory& memory, const lift::Module& module, std::uint64_t base) {
    std::set<std::uint64_t> places;
    for (const auto& relocation : module.relocations) {
        if (relocation.type != lift::kRelocRelative) {
            return Failf(Errc::kUnsupported, "relocation type {} at main+{:#x}", relocation.type, relocation.offset);
        }
        if (relocation.symbol != 0 || relocation.offset > UINT64_MAX - base) {
            return Failf(Errc::kCorrupt, "invalid relative relocation at main+{:#x}", relocation.offset);
        }
        const auto next = places.lower_bound(relocation.offset);
        if ((next != places.end() && *next - relocation.offset < sizeof(std::uint64_t)) ||
            (next != places.begin() && relocation.offset - *std::prev(next) < sizeof(std::uint64_t))) {
            return Failf(Errc::kCorrupt, "overlapping relocation at main+{:#x}", relocation.offset);
        }
        places.emplace_hint(next, relocation.offset);

        const auto addend = static_cast<std::uint64_t>(relocation.addend);
        if ((relocation.addend < 0 && (UINT64_C(0) - addend) > base) ||
            (relocation.addend >= 0 && addend > UINT64_MAX - base)) {
            return Failf(Errc::kCorrupt, "relative relocation overflows at main+{:#x}", relocation.offset);
        }
        const std::uint64_t value = base + addend;
        if (!memory.Write(base + relocation.offset, std::as_bytes(std::span(&value, 1)))) {
            return Failf(Errc::kCorrupt, "relocation target main+{:#x} is outside writable memory", relocation.offset);
        }
    }
    return {};
}

}  // namespace

Result<GuestMemory> LoadBootImage(const std::filesystem::path& path, const BiwaNsoProgram& program,
                                 std::uint64_t base) {
    Sha256Digest build_id;
    Sha256Digest digest;
    std::ranges::copy(program.build_id, build_id.begin());
    std::ranges::copy(program.sha256, digest.begin());
    auto nso = nx::ReadPinnedNso(path, build_id, digest);
    if (!nso) {
        return std::unexpected(std::move(nso).error());
    }
    const auto bss_size = nso->bss_size;
    auto module = lift::LoadModule(std::move(*nso));
    if (!module) {
        return std::unexpected(std::move(module).error());
    }
    if (module->text.end != program.text_size || !nx::RangeFits(program.entry, 4, program.text_size)) {
        return Fail(Errc::kCorrupt, "compiled entry or text size differs from the loaded module");
    }
    const auto& bss = module->bss;
    if (bss.end < bss.begin || bss.Size() != bss_size || (bss_size && bss.begin < module->data.end) ||
        bss.end > nx::kMaxNsoImageSize) {
        return Fail(Errc::kCorrupt, "invalid NSO BSS range");
    }
    if (base % 4096 != 0 || std::max<std::uint64_t>(module->image.size(), bss.end) > UINT64_MAX - base) {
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
    BIWA_RETURN_IF_ERROR(map_segment(module->data, kReadWrite));
    if (bss_size) {
        BIWA_RETURN_IF_ERROR(memory.Map(base + bss.begin, bss_size, kReadWrite));
    }
    BIWA_RETURN_IF_ERROR(ApplyRelocations(memory, *module, base));
    return memory;
}

Result<BootReport> BootNso(const std::filesystem::path& path, const BiwaNsoProgram& program, BootOptions options) {
    auto memory = LoadBootImage(path, program, options.base);
    if (!memory) {
        return std::unexpected(std::move(memory).error());
    }
    BIWA_RETURN_IF_ERROR(memory->Map(kStackBase, kStackSize, kReadWrite));
    if (!options.thunks.empty()) {
        if (options.thunk_base == 0 || options.thunk_base % 4 != 0 ||
            options.thunks.size() > (UINT64_MAX - options.thunk_base) / 4) {
            return Fail(Errc::kInvalidArgument, "invalid guest thunk range");
        }
        // Reserve the slots without guest read, write, or instruction-fetch access.
        BIWA_RETURN_IF_ERROR(memory->Map(options.thunk_base, options.thunks.size() * 4, GuestAccess::kNone));
    }

    BootReport report;
    report.cpu.sp = kStackBase + kStackSize;
    Execution execution{.memory = *memory, .coverage = {}};
    BiwaNsoContext context{
        .base = options.base, .state = &execution, .read = ReadGuest, .write = WriteGuest, .fallback = Fallback,
        .fault_address = 0, .svc = 0, .port_data = options.port_data,
        .thunk_base = options.thunk_base, .thunks = options.thunks.data(), .thunk_count = options.thunks.size(),
        .probe = ProbeGuest,
    };
    report.result = biwa_nso_execute(&program, &report.cpu, &context, UINT64_MAX - 3, options.max_blocks);
    report.fault_address = context.fault_address;
    report.svc = context.svc;
    report.interpreted_instructions = execution.interpreted;
    report.coverage.assign(execution.coverage.begin(), execution.coverage.end());
    return report;
}

}  // namespace biwa::runtime
