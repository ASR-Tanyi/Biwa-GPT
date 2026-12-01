// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/nvn.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace biwa::graphics {
namespace {

constexpr std::uint32_t kRgbaMask = 0xf;

std::uint32_t W(const BiwaCpu& cpu, unsigned reg) {
    return static_cast<std::uint32_t>(cpu.x[reg]);
}

template <typename T>
bool ReadGuest(BiwaNsoContext& context, std::uint64_t address, T& out) {
    return context.read && context.read(context.state, address, &out, sizeof(out));
}

BiwaNsoResult MemoryFault(BiwaNsoContext& context, std::uint64_t address) {
    context.fault_address = address;
    return BIWA_NSO_MEMORY_FAULT;
}

}  // namespace

NvnFrame::NvnFrame(FrameMode mode, NvnObjects objects) : mode_(mode), objects_(objects) {}

template <NvnFrame::Handler handler>
BiwaNsoResult NvnFrame::Invoke(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto* self = static_cast<NvnFrame*>(context->port_data);
    return self ? (self->*handler)(*cpu, *context) : BIWA_NSO_HOST_CALLBACK_FAILED;
}

const std::array<NvnFrame::Procedure, NvnFrame::kProcedureCount> NvnFrame::kProcedures{{
    {"nvnDeviceGetProcAddress", Invoke<&NvnFrame::GetProcAddress>},
    {"nvnQueueAcquireTexture", Invoke<&NvnFrame::AcquireTexture>},
    {"nvnCommandBufferBeginRecording", Invoke<&NvnFrame::BeginRecording>},
    {"nvnCommandBufferSetRenderTargets", Invoke<&NvnFrame::SetRenderTargets>},
    {"nvnCommandBufferClearColor", Invoke<&NvnFrame::ClearColor>},
    {"nvnCommandBufferEndRecording", Invoke<&NvnFrame::EndRecording>},
    {"nvnQueueSubmitCommands", Invoke<&NvnFrame::SubmitCommands>},
    {"nvnQueuePresentTexture", Invoke<&NvnFrame::PresentTexture>},
}};

std::span<const BiwaGuestThunk> NvnFrame::Thunks() {
    static const auto table = [] {
        std::array<BiwaGuestThunk, kProcedureCount> slots{};
        std::ranges::transform(kProcedures, slots.begin(), &Procedure::invoke);
        return slots;
    }();
    return table;
}

BiwaNsoResult NvnFrame::Bootstrap(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto* self = static_cast<NvnFrame*>(context->port_data);
    return self ? self->Lookup(*cpu, *context, cpu->x[0], true) : BIWA_NSO_HOST_CALLBACK_FAILED;
}

BiwaNsoResult NvnFrame::Lookup(BiwaCpu& cpu, BiwaNsoContext& context, std::uint64_t address, bool bootstrap) {
    const auto slots = Thunks();
    if (context.thunks != slots.data() || context.thunk_count != slots.size()) {
        return Stop("NVN lookup", "procedure slots are unavailable");
    }

    std::array<char, 128> name;
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (i > UINT64_MAX - address) {
            return MemoryFault(context, UINT64_MAX);
        }
        if (!ReadGuest(context, address + i, name[i])) {
            return MemoryFault(context, address + i);
        }
        if (name[i] == '\0') {
            const auto procedures = std::span(kProcedures).first(bootstrap ? 1 : kProcedures.size());
            const auto it = std::ranges::find(procedures, std::string_view(name.data(), i), &Procedure::name);
            cpu.x[0] = it == procedures.end() ? 0 : context.thunk_base + 4 * (it - procedures.begin());
            return BIWA_NSO_OK;
        }
    }
    return Stop("NVN lookup", "procedure name is too long");
}

BiwaNsoResult NvnFrame::GetProcAddress(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (cpu.x[0] != 0 && cpu.x[0] != objects_.device) {
        return Stop("nvnDeviceGetProcAddress", "unknown device");
    }
    return Lookup(cpu, context, cpu.x[1], false);
}

BiwaNsoResult NvnFrame::AcquireTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (cpu.x[0] != objects_.queue || cpu.x[1] != objects_.window) {
        return Stop("nvnQueueAcquireTexture", "unknown queue or window");
    }
    if (acquired_) {
        cpu.x[0] = 1;
        return BIWA_NSO_OK;
    }
    const std::int32_t index = 0;
    const auto address = cpu.x[2];
    if (!context.write || !context.write(context.state, address, &index, sizeof(index))) {
        return MemoryFault(context, address);
    }
    acquired_ = true;
    submitted_ = false;
    cpu.x[0] = 0;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BeginRecording(BiwaCpu& cpu, BiwaNsoContext&) {
    if (cpu.x[0] != objects_.command_buffer || recording_) {
        return Stop("nvnCommandBufferBeginRecording", "command buffer unavailable");
    }
    recording_ = true;
    has_target_ = false;
    recorded_ = {};
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetRenderTargets(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (cpu.x[0] != objects_.command_buffer || !recording_ || W(cpu, 1) != 1 || cpu.x[4] || cpu.x[5]) {
        return Stop("nvnCommandBufferSetRenderTargets", "expected one color target during recording");
    }
    std::uint64_t texture = 0;
    if (!ReadGuest(context, cpu.x[2], texture)) {
        return MemoryFault(context, cpu.x[2]);
    }
    std::uint64_t view = 0;
    if (cpu.x[3] && !ReadGuest(context, cpu.x[3], view)) {
        return MemoryFault(context, cpu.x[3]);
    }
    if (texture != objects_.texture || view) {
        return Stop("nvnCommandBufferSetRenderTargets", "unknown texture or unsupported view");
    }
    has_target_ = true;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::ClearColor(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto mask = W(cpu, 3);
    if (cpu.x[0] != objects_.command_buffer || !recording_ || !has_target_ || W(cpu, 1) != 0 || (mask & ~kRgbaMask)) {
        return Stop("nvnCommandBufferClearColor", "invalid target, recording state, or color mask");
    }
    std::array<float, 4> values;
    static_assert(sizeof(values) == 16);
    if (!ReadGuest(context, cpu.x[2], values)) {
        return MemoryFault(context, cpu.x[2]);
    }
    Clear command{.mask = mask};
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!std::isfinite(values[i])) {
            return Stop("nvnCommandBufferClearColor", "non-finite RGBA component");
        }
        command.color[i] = static_cast<std::uint8_t>(std::lround(std::clamp(values[i], 0.f, 1.f) * 255.f));
    }
    command.Apply(recorded_.color);
    recorded_.mask |= mask;
    return BIWA_NSO_OK;
}

void NvnFrame::Clear::Apply(Rgba8& destination) const {
    for (std::size_t i = 0; i < color.size(); ++i) {
        if (mask & (1u << i)) {
            destination[i] = color[i];
        }
    }
}

BiwaNsoResult NvnFrame::EndRecording(BiwaCpu& cpu, BiwaNsoContext&) {
    if (cpu.x[0] != objects_.command_buffer || !recording_ || next_handle_ == 0) {
        return Stop("nvnCommandBufferEndRecording", "command buffer or handle unavailable");
    }
    recordings_.emplace(next_handle_, recorded_);
    cpu.x[0] = next_handle_++;
    recording_ = false;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SubmitCommands(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto count = W(cpu, 1);
    const auto base = cpu.x[2];
    if (cpu.x[0] != objects_.queue || !acquired_ || count > INT32_MAX) {
        return Stop("nvnQueueSubmitCommands", "invalid queue, acquire state, or count");
    }
    if (count > (UINT64_MAX - base) / sizeof(std::uint64_t)) {
        return MemoryFault(context, base);
    }

    auto next = texture_color_;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto address = base + i * sizeof(std::uint64_t);
        std::uint64_t handle = 0;
        if (!ReadGuest(context, address, handle)) {
            return MemoryFault(context, address);
        }
        const auto command = recordings_.find(handle);
        if (command == recordings_.end()) {
            return Stop("nvnQueueSubmitCommands", "unknown command handle");
        }
        command->second.Apply(next);
    }
    texture_color_ = next;
    submitted_ |= count != 0;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::PresentTexture(BiwaCpu& cpu, BiwaNsoContext&) {
    if (cpu.x[0] != objects_.queue || cpu.x[1] != objects_.window || W(cpu, 2) != 0 || !acquired_ || !submitted_) {
        return Stop("nvnQueuePresentTexture", "expected a submitted frame for the acquired texture");
    }
    if (!target_) {
        auto opened = VulkanFrame::Create(mode_);
        if (!opened) {
            failure_ = std::move(opened).error();
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        target_.emplace(std::move(*opened));
    }
    auto result = target_->Clear(texture_color_);
    if (!result) {
        failure_ = std::move(result).error();
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    pixel_ = *result;
    ++frames_;
    acquired_ = false;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::Stop(std::string_view operation, std::string_view reason) {
    failure_.emplace(Errc::kInvalidArgument, std::format("{}: {}", operation, reason));
    return BIWA_NSO_HOST_CALLBACK_FAILED;
}

void NvnFrame::WaitForClose() {
    if (target_) {
        target_->WaitForClose();
    }
}

}  // namespace biwa::graphics
