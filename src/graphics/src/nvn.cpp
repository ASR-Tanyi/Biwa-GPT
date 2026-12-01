// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/nvn.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

namespace biwa::graphics {
namespace {

constexpr std::uint32_t kRgbaMask = 0xf;
constexpr std::uint32_t kTexture2D = 1;
constexpr std::uint32_t kRgba8Format = 0x25;
constexpr std::uint32_t kTriangles = 4;
constexpr std::uint32_t kCachedPool = 0x24;
constexpr std::uint64_t kPoolPage = 4096;

bool Overlaps(std::uint64_t left, std::uint64_t left_size, std::uint64_t right, std::uint64_t right_size) {
    if (left_size == 0 || right_size == 0) {
        return false;
    }
    return left <= right ? right - left < left_size : left - right < right_size;
}

std::uint32_t W(const BiwaCpu& cpu, unsigned reg) {
    return static_cast<std::uint32_t>(cpu.x[reg]);
}

template <typename T>
bool ReadGuest(BiwaNsoContext& context, std::uint64_t address, T& out) {
    return context.read && context.read(context.state, address, &out, sizeof(out));
}

template <typename T>
bool WriteGuest(BiwaNsoContext& context, std::uint64_t address, const T& data) {
    return context.write && context.write(context.state, address, &data, sizeof(data));
}

bool Probe(BiwaNsoContext& context, std::uint64_t address, std::size_t size, bool writable) {
    return context.probe && context.probe(context.state, address, size, writable);
}

BiwaNsoResult MemoryFault(BiwaNsoContext& context, std::uint64_t address) {
    context.fault_address = address;
    return BIWA_NSO_MEMORY_FAULT;
}

}  // namespace

NvnFrame::NvnFrame(FrameMode mode, FramePipeline pipeline) : mode_(mode), pipeline_(pipeline) {}

template <NvnFrame::Handler handler>
BiwaNsoResult NvnFrame::Invoke(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto* self = static_cast<NvnFrame*>(context->port_data);
    return self ? (self->*handler)(*cpu, *context) : BIWA_NSO_HOST_CALLBACK_FAILED;
}

std::span<const NvnFrame::Procedure> NvnFrame::Procedures() {
    static constexpr Procedure entries[] = {
        {"nvnDeviceGetProcAddress", Invoke<&NvnFrame::GetProcAddress>},
        {"nvnDeviceBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kDevice>>},
        {"nvnDeviceBuilderSetFlags", Invoke<&NvnFrame::SetBuilderFields<Object::kDevice, &Builder::flags>>},
        {"nvnDeviceInitialize", Invoke<&NvnFrame::Initialize<Object::kDevice>>},
        {"nvnDeviceFinalize", Invoke<&NvnFrame::Finalize<Object::kDevice>>},
        {"nvnDeviceFinalizeCommandHandle", Invoke<&NvnFrame::FinalizeHandle>},
        {"nvnQueueBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kQueue>>},
        {"nvnQueueBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kQueue>>},
        {"nvnQueueInitialize", Invoke<&NvnFrame::Initialize<Object::kQueue>>},
        {"nvnQueueFinalize", Invoke<&NvnFrame::Finalize<Object::kQueue>>},
        {"nvnMemoryPoolBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kPool>>},
        {"nvnMemoryPoolBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kPool>>},
        {"nvnMemoryPoolBuilderSetStorage",
         Invoke<&NvnFrame::SetBuilderFields<Object::kPool, &Builder::storage, &Builder::byte_count_or_offset>>},
        {"nvnMemoryPoolBuilderSetFlags", Invoke<&NvnFrame::SetBuilderFields<Object::kPool, &Builder::flags>>},
        {"nvnMemoryPoolInitialize", Invoke<&NvnFrame::Initialize<Object::kPool>>},
        {"nvnMemoryPoolMap", Invoke<&NvnFrame::MapPool>},
        {"nvnMemoryPoolGetSize", Invoke<&NvnFrame::PoolSize>},
        {"nvnMemoryPoolFinalize", Invoke<&NvnFrame::Finalize<Object::kPool>>},
        {"nvnBufferBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kBuffer>>},
        {"nvnBufferBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kBuffer>>},
        {"nvnBufferBuilderSetStorage",
         Invoke<&NvnFrame::SetBuilderFields<Object::kBuffer, &Builder::storage, &Builder::byte_count_or_offset,
                                             &Builder::byte_count>>},
        {"nvnBufferInitialize", Invoke<&NvnFrame::Initialize<Object::kBuffer>>},
        {"nvnBufferFinalize", Invoke<&NvnFrame::Finalize<Object::kBuffer>>},
        {"nvnBufferGetAddress", Invoke<&NvnFrame::BufferAddress>},
        {"nvnTextureBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kTexture>>},
        {"nvnTextureBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kTexture>>},
        {"nvnTextureBuilderSetTarget", Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::target>>},
        {"nvnTextureBuilderSetFormat", Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::format>>},
        {"nvnTextureBuilderSetSize2D",
         Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::width, &Builder::height>>},
        {"nvnTextureBuilderSetStorage",
         Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::storage, &Builder::byte_count_or_offset>>},
        {"nvnTextureInitialize", Invoke<&NvnFrame::Initialize<Object::kTexture>>},
        {"nvnTextureFinalize", Invoke<&NvnFrame::Finalize<Object::kTexture>>},
        {"nvnWindowBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kWindow>>},
        {"nvnWindowBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kWindow>>},
        {"nvnWindowBuilderSetTextures", Invoke<&NvnFrame::WindowTextures>},
        {"nvnWindowInitialize", Invoke<&NvnFrame::Initialize<Object::kWindow>>},
        {"nvnWindowFinalize", Invoke<&NvnFrame::Finalize<Object::kWindow>>},
        {"nvnCommandBufferInitialize", Invoke<&NvnFrame::Initialize<Object::kCommandBuffer>>},
        {"nvnCommandBufferFinalize", Invoke<&NvnFrame::Finalize<Object::kCommandBuffer>>},
        {"nvnQueueAcquireTexture", Invoke<&NvnFrame::AcquireTexture>},
        {"nvnCommandBufferBeginRecording", Invoke<&NvnFrame::BeginRecording>},
        {"nvnCommandBufferSetRenderTargets", Invoke<&NvnFrame::SetRenderTargets>},
        {"nvnCommandBufferClearColor", Invoke<&NvnFrame::ClearColor>},
        {"nvnCommandBufferBindVertexBuffer", Invoke<&NvnFrame::BindVertexBuffer>},
        {"nvnCommandBufferDrawArrays", Invoke<&NvnFrame::DrawArrays>},
        {"nvnCommandBufferEndRecording", Invoke<&NvnFrame::EndRecording>},
        {"nvnQueueSubmitCommands", Invoke<&NvnFrame::SubmitCommands>},
        {"nvnQueuePresentTexture", Invoke<&NvnFrame::PresentTexture>},
    };
    return entries;
}

std::span<const BiwaGuestThunk> NvnFrame::Thunks() {
    static const auto slots = [] {
        const auto entries = Procedures();
        std::vector<BiwaGuestThunk> table(entries.size());
        std::ranges::transform(entries, table.begin(), &Procedure::invoke);
        return table;
    }();
    return slots;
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
            const auto procedures = bootstrap ? Procedures().first(1) : Procedures();
            const auto it = std::ranges::find(procedures, std::string_view(name.data(), i), &Procedure::name);
            cpu.x[0] = it == procedures.end() ? 0 : context.thunk_base + 4 * (it - procedures.begin());
            return BIWA_NSO_OK;
        }
    }
    return Stop("NVN lookup", "procedure name is too long");
}

BiwaNsoResult NvnFrame::GetProcAddress(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (cpu.x[0] != 0 && !IsObject(Object::kDevice, cpu.x[0])) {
        return Stop("nvnDeviceGetProcAddress", "unknown device");
    }
    return Lookup(cpu, context, cpu.x[1], false);
}

const NvnFrame::ObjectLayout& NvnFrame::Layout(Object kind) {
    // Opaque guest storage sizes for the Switch ABI covered by this renderer.
    static constexpr ObjectLayout layouts[] = {
        {0x3000, 0x40, "device"},
        {0x2000, 0x40, "queue"},
        {0x100, 0x40, "memory pool"},
        {0xc0, 0x80, "texture"},
        {0x180, 0x40, "window"},
        {0xa0, 0, "command buffer"},
        {0x30, 0x40, "buffer"},
    };
    static_assert(std::size(layouts) == static_cast<std::size_t>(Object::kCount));
    return layouts[static_cast<std::size_t>(kind)];
}

std::uint64_t NvnFrame::BuilderTag(Object kind) {
    return UINT64_C(0x424957415f4e5600) | (1 + static_cast<std::uint64_t>(kind));
}

NvnFrame::Builder NvnFrame::DefaultBuilder(Object kind) {
    return {.tag = BuilderTag(kind), .target = kind == Object::kTexture ? kTexture2D : 0};
}

std::uint64_t NvnFrame::Address(Object kind) const {
    return objects_[static_cast<std::size_t>(kind)];
}

bool NvnFrame::IsObject(Object kind, std::uint64_t address) const {
    return address != 0 && address == Address(kind);
}

bool NvnFrame::OverlapsObjects(std::uint64_t address, std::uint64_t size) const {
    for (std::size_t i = 0; i < objects_.size(); ++i) {
        if (objects_[i] && Overlaps(address, size, objects_[i], Layout(static_cast<Object>(i)).size)) {
            return true;
        }
    }
    return false;
}

BiwaNsoResult NvnFrame::ReadBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address,
                                    Builder& builder, bool allow_uninitialized) {
    const auto& layout = Layout(kind);
    if (address == 0 || address % alignof(Builder) != 0 ||
        !Probe(context, address, layout.builder_size, false) || !ReadGuest(context, address, builder)) {
        return MemoryFault(context, address);
    }
    if (builder.tag != BuilderTag(kind)) {
        if (!allow_uninitialized) {
            return Stop(layout.name, "builder has not been initialized");
        }
        builder = DefaultBuilder(kind);
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::WriteBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address, const Builder& builder) {
    const auto& layout = Layout(kind);
    if (OverlapsObjects(address, layout.builder_size) ||
        Overlaps(address, layout.builder_size, pool_address_, pool_size_)) {
        return Stop(layout.name, "builder overlaps an active object or pool");
    }
    if (!Probe(context, address, layout.builder_size, true) || !WriteGuest(context, address, builder)) {
        return MemoryFault(context, address);
    }
    return BIWA_NSO_OK;
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::SetDefaults(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder previous;
    const auto read = ReadBuilder(context, kind, cpu.x[0], previous, true);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    auto builder = DefaultBuilder(kind);
    builder.device = previous.device;
    return WriteBuilder(context, kind, cpu.x[0], builder);
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::SetDevice(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (!IsObject(Object::kDevice, cpu.x[1])) {
        return Stop(Layout(kind).name, "builder requires an initialized device");
    }
    Builder builder;
    const auto read = ReadBuilder(context, kind, cpu.x[0], builder, true);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    builder.device = cpu.x[1];
    return WriteBuilder(context, kind, cpu.x[0], builder);
}

template <NvnFrame::Object kind, auto... fields>
BiwaNsoResult NvnFrame::SetBuilderFields(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, kind, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    // x0 holds the builder pointer. Write the remaining arguments in register order.
    unsigned reg = 1;
    ((builder.*fields = static_cast<std::remove_reference_t<decltype(builder.*fields)>>(cpu.x[reg++])), ...);
    return WriteBuilder(context, kind, cpu.x[0], builder);
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::Initialize(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto address = cpu.x[0];
    const auto& layout = Layout(kind);
    if (address == 0 || address % alignof(Builder) != 0 || !Probe(context, address, layout.size, true)) {
        return MemoryFault(context, address);
    }
    const auto reject = [&cpu] {
        cpu.x[0] = 0;
        return BIWA_NSO_OK;
    };
    if (Address(kind) || OverlapsObjects(address, layout.size) ||
        Overlaps(address, layout.size, pool_address_, pool_size_)) {
        return reject();
    }

    Builder builder;
    if constexpr (kind == Object::kCommandBuffer) {
        builder.device = cpu.x[1];
    } else {
        if (Overlaps(address, layout.size, cpu.x[1], layout.builder_size)) {
            return reject();
        }
        const auto read = ReadBuilder(context, kind, cpu.x[1], builder);
        if (read != BIWA_NSO_OK) {
            return read;
        }
    }
    if constexpr (kind == Object::kDevice) {
        if (builder.flags != 0) {
            return reject();
        }
    } else {
        if (!IsObject(Object::kDevice, builder.device)) {
            return reject();
        }
    }

    if constexpr (kind == Object::kPool) {
        const auto size = builder.byte_count_or_offset;
        if (builder.flags != kCachedPool || builder.storage == 0 || builder.storage % kPoolPage != 0 ||
            size == 0 || size % kPoolPage != 0 || size > std::numeric_limits<std::size_t>::max() ||
            OverlapsObjects(builder.storage, size) || Overlaps(builder.storage, size, address, layout.size)) {
            return reject();
        }
        if (!Probe(context, builder.storage, static_cast<std::size_t>(size), false) ||
            !Probe(context, builder.storage, static_cast<std::size_t>(size), true)) {
            return MemoryFault(context, builder.storage);
        }
        pool_address_ = builder.storage;
        pool_size_ = size;
    }
    if constexpr (kind == Object::kBuffer) {
        const auto offset = builder.byte_count_or_offset;
        if (!IsObject(Object::kPool, builder.storage) || offset > pool_size_ ||
            builder.byte_count == 0 || builder.byte_count > pool_size_ - offset) {
            return reject();
        }
        buffer_address_ = pool_address_ + offset;
        buffer_size_ = builder.byte_count;
    }
    if constexpr (kind == Object::kTexture) {
        const auto offset = builder.byte_count_or_offset;
        const auto pixels = std::uint64_t{builder.width} * builder.height;
        if (!IsObject(Object::kPool, builder.storage) || builder.target != kTexture2D ||
            builder.format != kRgba8Format || builder.width == 0 || builder.width > INT32_MAX ||
            builder.height == 0 || builder.height > INT32_MAX || offset > pool_size_ ||
            pixels > (pool_size_ - offset) / 4) {
            return reject();
        }
        const FrameExtent extent{builder.width, builder.height};
        if (extent != texture_extent_) {
            target_.reset();
        }
        texture_extent_ = extent;
        texture_color_ = {};
        texture_triangles_.clear();
    }
    if constexpr (kind == Object::kWindow) {
        if (!IsObject(Object::kTexture, builder.storage)) {
            return reject();
        }
    }

    objects_[static_cast<std::size_t>(kind)] = address;
    cpu.x[0] = 1;
    return BIWA_NSO_OK;
}

bool NvnFrame::InUse(Object kind) const {
    switch (kind) {
        case Object::kDevice:
            return std::ranges::any_of(std::span(objects_).subspan(1), [](auto address) { return address != 0; }) ||
                   !recordings_.empty();
        case Object::kPool:
            return Address(Object::kTexture) != 0 || Address(Object::kBuffer) != 0;
        case Object::kBuffer:
            return recording_ && vertex_size_ != 0;
        case Object::kTexture:
            return Address(Object::kWindow) != 0 || (recording_ && has_target_) || !recordings_.empty();
        case Object::kQueue:
        case Object::kWindow:
            return acquired_;
        case Object::kCommandBuffer:
            return recording_;
        case Object::kCount:
            return false;
    }
    return false;
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::Finalize(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(kind, cpu.x[0]) || InUse(kind)) {
        return Stop(Layout(kind).name, "cannot finalize an unknown or referenced object");
    }
    objects_[static_cast<std::size_t>(kind)] = 0;
    if constexpr (kind == Object::kPool) {
        pool_address_ = 0;
        pool_size_ = 0;
    }
    if constexpr (kind == Object::kBuffer) {
        buffer_address_ = 0;
        buffer_size_ = 0;
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::MapPool(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kPool, cpu.x[0])) {
        return Stop("nvnMemoryPoolMap", "unknown pool");
    }
    cpu.x[0] = pool_address_;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::PoolSize(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kPool, cpu.x[0])) {
        return Stop("nvnMemoryPoolGetSize", "unknown pool");
    }
    cpu.x[0] = pool_size_;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BufferAddress(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kBuffer, cpu.x[0])) {
        return Stop("nvnBufferGetAddress", "unknown buffer");
    }
    cpu.x[0] = buffer_address_;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::WindowTextures(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, Object::kWindow, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    if (W(cpu, 1) != 1) {
        return Stop("nvnWindowBuilderSetTextures", "expected one texture");
    }
    if (!ReadGuest(context, cpu.x[2], builder.storage)) {
        return MemoryFault(context, cpu.x[2]);
    }
    return WriteBuilder(context, Object::kWindow, cpu.x[0], builder);
}

BiwaNsoResult NvnFrame::FinalizeHandle(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kDevice, cpu.x[0]) || recordings_.erase(cpu.x[1]) == 0) {
        return Stop("nvnDeviceFinalizeCommandHandle", "unknown device or command handle");
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::AcquireTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (!IsObject(Object::kQueue, cpu.x[0]) || !IsObject(Object::kWindow, cpu.x[1])) {
        return Stop("nvnQueueAcquireTexture", "unknown queue or window");
    }
    if (acquired_) {
        cpu.x[0] = 1;
        return BIWA_NSO_OK;
    }
    const std::int32_t index = 0;
    const auto address = cpu.x[2];
    if (!WriteGuest(context, address, index)) {
        return MemoryFault(context, address);
    }
    acquired_ = true;
    submitted_ = false;
    cpu.x[0] = 0;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BeginRecording(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kCommandBuffer, cpu.x[0]) || recording_) {
        return Stop("nvnCommandBufferBeginRecording", "command buffer unavailable");
    }
    recording_ = true;
    has_target_ = false;
    recorded_ = {};
    vertex_address_ = 0;
    vertex_size_ = 0;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetRenderTargets(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (!IsObject(Object::kCommandBuffer, cpu.x[0]) || !recording_ || W(cpu, 1) != 1 || cpu.x[4] || cpu.x[5]) {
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
    if (!IsObject(Object::kTexture, texture) || view) {
        return Stop("nvnCommandBufferSetRenderTargets", "unknown texture or unsupported view");
    }
    has_target_ = true;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::ClearColor(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto mask = W(cpu, 3);
    if (!IsObject(Object::kCommandBuffer, cpu.x[0]) || !recording_ || !has_target_ || W(cpu, 1) != 0 || (mask & ~kRgbaMask)) {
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
    if (mask != 0 && !recorded_.triangles.empty()) {
        if (mask != kRgbaMask) {
            return Stop("nvnCommandBufferClearColor", "masked clear after a draw is unsupported");
        }
        recorded_.triangles.clear();
    }
    command.Apply(recorded_.clear.color);
    recorded_.clear.mask |= mask;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BindVertexBuffer(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto address = cpu.x[2];
    const auto size = cpu.x[3];
    if (!IsObject(Object::kCommandBuffer, cpu.x[0]) || !recording_ || W(cpu, 1) != 0 ||
        address < buffer_address_ || address % alignof(DrawVertex) != 0 || size == 0) {
        return Stop("nvnCommandBufferBindVertexBuffer", "invalid buffer, stream, or recording state");
    }
    const auto offset = address - buffer_address_;
    if (offset > buffer_size_ || size > buffer_size_ - offset) {
        return Stop("nvnCommandBufferBindVertexBuffer", "vertex range lies outside the buffer");
    }
    vertex_address_ = address;
    vertex_size_ = size;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::DrawArrays(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto first = W(cpu, 2);
    if (!IsObject(Object::kCommandBuffer, cpu.x[0]) || !recording_ || !has_target_ ||
        pipeline_ != FramePipeline::kPositionColor || W(cpu, 1) != kTriangles || first > INT32_MAX || W(cpu, 3) != 3) {
        return Stop("nvnCommandBufferDrawArrays", "expected one triangle using the position/color pipeline");
    }
    const auto offset = std::uint64_t{first} * sizeof(DrawVertex);
    DrawTriangle triangle;
    if (offset > vertex_size_ || sizeof(triangle) > vertex_size_ - offset) {
        return Stop("nvnCommandBufferDrawArrays", "draw exceeds the bound vertex range");
    }
    const auto address = vertex_address_ + offset;
    if (!ReadGuest(context, address, triangle)) {
        return MemoryFault(context, address);
    }
    if (std::ranges::any_of(triangle, [](const auto& point) {
            return !std::isfinite(point.x) || !std::isfinite(point.y);
        })) {
        return Stop("nvnCommandBufferDrawArrays", "non-finite vertex position");
    }
    recorded_.triangles.push_back(triangle);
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
    if (!IsObject(Object::kCommandBuffer, cpu.x[0]) || !recording_ || next_handle_ == 0) {
        return Stop("nvnCommandBufferEndRecording", "command buffer or handle unavailable");
    }
    recordings_.emplace(next_handle_, std::move(recorded_));
    cpu.x[0] = next_handle_++;
    recording_ = false;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SubmitCommands(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto count = W(cpu, 1);
    const auto base = cpu.x[2];
    if (!IsObject(Object::kQueue, cpu.x[0]) || !acquired_ || count > INT32_MAX) {
        return Stop("nvnQueueSubmitCommands", "invalid queue, acquire state, or count");
    }
    if (count > (UINT64_MAX - base) / sizeof(std::uint64_t)) {
        return MemoryFault(context, base);
    }

    auto next_color = texture_color_;
    auto next_triangles = texture_triangles_;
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
        const auto& [clear, triangles] = command->second;
        if (clear.mask == kRgbaMask) {
            next_triangles.clear();
        } else if (clear.mask != 0 && !next_triangles.empty()) {
            return Stop("nvnQueueSubmitCommands", "masked clear after a draw is unsupported");
        }
        clear.Apply(next_color);
        next_triangles.insert(next_triangles.end(), triangles.begin(), triangles.end());
    }
    texture_color_ = next_color;
    texture_triangles_ = std::move(next_triangles);
    submitted_ |= count != 0;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::PresentTexture(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kQueue, cpu.x[0]) || !IsObject(Object::kWindow, cpu.x[1]) || W(cpu, 2) != 0 || !acquired_ || !submitted_) {
        return Stop("nvnQueuePresentTexture", "expected a submitted frame for the acquired texture");
    }
    if (!target_) {
        auto opened = VulkanFrame::Create(mode_, texture_extent_, pipeline_);
        if (!opened) {
            failure_ = std::move(opened).error();
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        target_.emplace(std::move(*opened));
    }
    auto result = target_->Render(texture_color_, texture_triangles_);
    if (!result) {
        failure_ = std::move(result).error();
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    pixels_ = *result;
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
